// SPDX-License-Identifier: GPL-2.0-or-later

#include "dpdfnet-model.hpp"

#ifdef DPDFNET_HAVE_CEVA
#include <dpdfnet-ceva.h>
#endif

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <system_error>

#ifdef __APPLE__
#include <cerrno>
#include <xlocale.h>
#endif

namespace {

constexpr float kMaxMetadataFloatMagnitude = 1'000'000.0f;

// Parses all of token as a float the way std::from_chars does: no leading
// whitespace or plus sign, no hexadecimal, and no locale.
bool parse_float(std::string_view token, float &number) {
#ifdef __APPLE__
  // Apple's standard library has no floating-point std::from_chars on the
  // macOS versions the plugin supports. strtof_l with a null locale parses
  // in the C locale; the checks reject what it accepts beyond from_chars.
  if (token.empty() ||
      std::string_view(" \t\n\v\f\r+").find(token.front()) !=
          std::string_view::npos ||
      token.find_first_of("xX") != std::string_view::npos)
    return false;
  const std::string text(token);
  char *end = nullptr;
  errno = 0;
  number = strtof_l(text.c_str(), &end, nullptr);
  return end == text.c_str() + text.size() &&
         !(errno == ERANGE && number == 0.0f);
#else
  const char *end = token.data() + token.size();
  const auto result = std::from_chars(token.data(), end, number);
  return result.ec == std::errc() && result.ptr == end;
#endif
}

void validate_tensor_contract(const Ort::TypeInfo &type_info,
                              const char *tensor_description,
                              const std::vector<int64_t> &expected_shape) {
  if (type_info.GetONNXType() != ONNX_TYPE_TENSOR) {
    throw std::runtime_error(std::string("DPDFNet ") + tensor_description +
                             " must be a tensor");
  }

  const auto tensor_info = type_info.GetTensorTypeAndShapeInfo();
  if (tensor_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
    throw std::runtime_error(std::string("DPDFNet ") + tensor_description +
                             " must use float32 values");
  }

  if (!tensor_info.HasShape()) {
    throw std::runtime_error(std::string("DPDFNet ") + tensor_description +
                             " must declare a shape");
  }

  const auto actual_shape = tensor_info.GetShape();
  if (actual_shape.size() != expected_shape.size()) {
    throw std::runtime_error(std::string("DPDFNet ") + tensor_description +
                             " has an incompatible rank");
  }

  for (size_t i = 0; i < actual_shape.size(); ++i) {
    const int64_t actual = actual_shape[i];
    if (actual == 0 || (actual > 0 && actual != expected_shape[i])) {
      throw std::runtime_error(std::string("DPDFNet ") + tensor_description +
                               " has an incompatible shape");
    }
  }
}

bool all_finite(const std::vector<float> &values) {
  size_t i = 0;
#if defined(_M_X64) || defined(__x86_64__)
  // Scan the recurrent state four floats at a time with baseline SSE2.
  // An all-ones exponent marks both infinities and NaNs.
  const __m128i exponent = _mm_set1_epi32(0x7f800000);
  for (; i + 4 <= values.size(); i += 4) {
    const __m128i bits = _mm_castps_si128(_mm_loadu_ps(values.data() + i));
    const __m128i invalid =
        _mm_cmpeq_epi32(_mm_and_si128(bits, exponent), exponent);
    if (_mm_movemask_epi8(invalid))
      return false;
  }
#endif
  for (; i < values.size(); ++i) {
    if (!std::isfinite(values[i]))
      return false;
  }
  return true;
}

OrtLoggingFunction onnxruntime_logger = nullptr;

} // namespace

// Another OBS plugin can load an older ONNX Runtime under the same name
// first, and the loader then hands this plugin that copy. Its API table for
// this version is null, and the C++ wrapper would dereference it.
DpdfnetModel::RuntimeCheck::RuntimeCheck() {
  const OrtApiBase *base = OrtGetApiBase();
  if (!base->GetApi(ORT_API_VERSION))
    throw std::runtime_error(
        std::string("ONNX Runtime ") + base->GetVersionString() +
        " is older than the version this plugin was built with. Another "
        "plugin may have loaded its own copy.");
}

void DpdfnetModel::set_logger(OrtLoggingFunction logger) {
  onnxruntime_logger = logger;
}

bool DpdfnetModel::disable_telemetry() {
#ifdef _WIN32
  // The Windows build reports through ETW instead, which env() turns off.
  return true;
#else
  return setenv("ORT_DISABLE_TELEMETRY", "1", 0) == 0;
#endif
}

Ort::Env &DpdfnetModel::env() {
  static Ort::Env instance = [] {
    // The plugin has already done this at load. Tools and tests have not.
    disable_telemetry();
    Ort::Env created =
        onnxruntime_logger
            ? Ort::Env(ORT_LOGGING_LEVEL_WARNING, "obs-dpdfnet",
                       onnxruntime_logger, nullptr)
            : Ort::Env(ORT_LOGGING_LEVEL_WARNING, "obs-dpdfnet");
    created.DisableTelemetryEvents();
    return created;
  }();
  return instance;
}

DpdfnetInference::DpdfnetInference(const std::filesystem::path &path,
                                   DpdfnetBackend backend)
    : model_path_(path), backend_(backend) {
  name_ = path.stem().u8string();
  if (name_.empty())
    name_ = path.filename().u8string();
}

void DpdfnetInference::allocate_buffers() {
  in_spec_.resize(static_cast<size_t>(freq_bins_) * 2);
  out_spec_.resize(in_spec_.size());
  state_a_ = initial_state_;
  state_b_ = initial_state_;
}

DpdfnetModel::DpdfnetModel(const std::filesystem::path &model_path)
    : DpdfnetInference(model_path, DpdfnetBackend::Onnx) {
  if (!std::filesystem::is_regular_file(model_path_))
    throw std::runtime_error("ONNX model file does not exist: " +
                             model_path_.u8string());

  session_options_.SetIntraOpNumThreads(1);
  session_options_.SetInterOpNumThreads(1);
  session_options_.SetGraphOptimizationLevel(
      GraphOptimizationLevel::ORT_ENABLE_ALL);

  session_ = std::make_unique<Ort::Session>(env(), model_path_.c_str(),
                                            session_options_);

  if (session_->GetInputCount() != 2 || session_->GetOutputCount() != 2)
    throw std::runtime_error(
        "DPDFNet ONNX model must expose exactly two inputs and two outputs");

  auto input_spec = session_->GetInputNameAllocated(0, allocator_);
  auto input_state = session_->GetInputNameAllocated(1, allocator_);
  auto output_spec = session_->GetOutputNameAllocated(0, allocator_);
  auto output_state = session_->GetOutputNameAllocated(1, allocator_);

  in_spec_name_ = input_spec.get();
  in_state_name_ = input_state.get();
  out_spec_name_ = output_spec.get();
  out_state_name_ = output_state.get();

  auto metadata = session_->GetModelMetadata();
  profile_ = metadata_value(metadata, "profile");
  sample_rate_ =
      parse_int(metadata_value(metadata, "sample_rate"), "sample_rate");
  n_fft_ = parse_int(metadata_value(metadata, "n_fft"), "n_fft");
  hop_size_ = parse_int(metadata_value(metadata, "hop_length"), "hop_length");
  freq_bins_ = parse_int(metadata_value(metadata, "freq_bins"), "freq_bins");

  const int state_size =
      parse_int(metadata_value(metadata, "state_size"), "state_size");
  const int erb_norm_state_size = parse_int(
      metadata_value(metadata, "erb_norm_state_size"), "erb_norm_state_size");
  const int spec_norm_state_size = parse_int(
      metadata_value(metadata, "spec_norm_state_size"), "spec_norm_state_size");

  if (n_fft_ <= 0 || hop_size_ <= 0 || freq_bins_ != (n_fft_ / 2 + 1))
    throw std::runtime_error(
        "DPDFNet model metadata has inconsistent FFT dimensions");
  if (state_size <= 0 || erb_norm_state_size < 0 || spec_norm_state_size < 0 ||
      erb_norm_state_size > state_size ||
      spec_norm_state_size > state_size - erb_norm_state_size) {
    throw std::runtime_error(
        "DPDFNet model metadata has inconsistent state dimensions");
  }
  if (sample_rate_ < 8000 || sample_rate_ > 384000)
    throw std::runtime_error(
        "DPDFNet model metadata sample_rate is out of supported range");
  if (n_fft_ < 64 || n_fft_ > 8192)
    throw std::runtime_error(
        "DPDFNet model metadata n_fft is out of supported range");
  if (hop_size_ > n_fft_)
    throw std::runtime_error(
        "DPDFNet model metadata hop_length is larger than n_fft");
  if (state_size > 8'000'000)
    throw std::runtime_error(
        "DPDFNet model metadata state_size is out of supported range");

  auto delay = metadata.LookupCustomMetadataMapAllocated("output_delay_hops",
                                                         allocator_);
  if (delay) {
    output_delay_hops_ = parse_int(delay.get(), "output_delay_hops");
  } else {
    auto type =
        metadata.LookupCustomMetadataMapAllocated("model_type", allocator_);
    auto version =
        metadata.LookupCustomMetadataMapAllocated("version", allocator_);
    // The original 48 kHz HR exports predate delay metadata. Both bundled
    // networks use this profile, with two mask hops followed by two DF hops.
    if (type && std::string_view(type.get()) == "dpdfnet" && version &&
        std::string_view(version.get()) == "1" &&
        profile_ == "dpdfnet2_48khz_hr" && sample_rate_ == 48000 &&
        n_fft_ == 960 && hop_size_ == 480) {
      output_delay_hops_ = 4;
    } else {
      throw std::runtime_error(
          "Custom ONNX model must declare output_delay_hops metadata");
    }
  }
  if (output_delay_hops_ < 0 || output_delay_hops_ > 16)
    throw std::runtime_error(
        "DPDFNet model metadata output_delay_hops is out of supported range");

  spec_shape_ = {1, 1, freq_bins_, 2};
  state_shape_ = {state_size};

  validate_tensor_contract(session_->GetInputTypeInfo(0), "spectrum input",
                           spec_shape_);
  validate_tensor_contract(session_->GetInputTypeInfo(1), "state input",
                           state_shape_);
  validate_tensor_contract(session_->GetOutputTypeInfo(0), "spectrum output",
                           spec_shape_);
  validate_tensor_contract(session_->GetOutputTypeInfo(1), "state output",
                           state_shape_);

  initial_state_.assign(static_cast<size_t>(state_size), 0.0f);

  auto erb_norm = parse_float_list(metadata_value(metadata, "erb_norm_init"),
                                   static_cast<size_t>(erb_norm_state_size),
                                   "erb_norm_init");
  auto spec_norm = parse_float_list(metadata_value(metadata, "spec_norm_init"),
                                    static_cast<size_t>(spec_norm_state_size),
                                    "spec_norm_init");

  std::copy(erb_norm.begin(), erb_norm.end(), initial_state_.begin());
  std::copy(spec_norm.begin(), spec_norm.end(),
            initial_state_.begin() + erb_norm_state_size);

  memory_info_ =
      Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

  allocate_buffers();

  spec_in_val_ = Ort::Value::CreateTensor<float>(
      memory_info_, in_spec_.data(), in_spec_.size(), spec_shape_.data(),
      spec_shape_.size());
  spec_out_val_ = Ort::Value::CreateTensor<float>(
      memory_info_, out_spec_.data(), out_spec_.size(), spec_shape_.data(),
      spec_shape_.size());
  initial_state_val_ = Ort::Value::CreateTensor<float>(
      memory_info_, initial_state_.data(), initial_state_.size(),
      state_shape_.data(), state_shape_.size());
  state_a_val_ = Ort::Value::CreateTensor<float>(
      memory_info_, state_a_.data(), state_a_.size(), state_shape_.data(),
      state_shape_.size());
  state_b_val_ = Ort::Value::CreateTensor<float>(
      memory_info_, state_b_.data(), state_b_.size(), state_shape_.data(),
      state_shape_.size());

  // The initial binding consumes the immutable model state once after reset.
  // The two steady-state bindings then ping-pong recurrent state without a
  // copy in either the processing or reset path.
  binding_initial_.emplace(*session_);
  binding_initial_->BindInput(in_spec_name_.c_str(), spec_in_val_);
  binding_initial_->BindInput(in_state_name_.c_str(), initial_state_val_);
  binding_initial_->BindOutput(out_spec_name_.c_str(), spec_out_val_);
  binding_initial_->BindOutput(out_state_name_.c_str(), state_a_val_);

  binding_a_.emplace(*session_);
  binding_a_->BindInput(in_spec_name_.c_str(), spec_in_val_);
  binding_a_->BindInput(in_state_name_.c_str(), state_a_val_);
  binding_a_->BindOutput(out_spec_name_.c_str(), spec_out_val_);
  binding_a_->BindOutput(out_state_name_.c_str(), state_b_val_);

  binding_b_.emplace(*session_);
  binding_b_->BindInput(in_spec_name_.c_str(), spec_in_val_);
  binding_b_->BindInput(in_state_name_.c_str(), state_b_val_);
  binding_b_->BindOutput(out_spec_name_.c_str(), spec_out_val_);
  binding_b_->BindOutput(out_state_name_.c_str(), state_a_val_);

  reset();
}

void DpdfnetInference::reset() noexcept {
  use_initial_state_ = true;
  parity_ = 0;
}

void DpdfnetModel::run(std::vector<float> &) {
  Ort::IoBinding &binding = use_initial_state_
                                ? *binding_initial_
                                : (parity_ == 0 ? *binding_a_ : *binding_b_);
  session_->Run(Ort::RunOptions{nullptr}, binding);
}

void DpdfnetInference::enhance() {
  auto &next_state =
      use_initial_state_ ? state_a_ : (parity_ == 0 ? state_b_ : state_a_);
  run(next_state);
  if (!all_finite(out_spec_))
    throw std::runtime_error(
        "DPDFNet model produced non-finite spectrum output");
  if (!all_finite(next_state))
    throw std::runtime_error("DPDFNet model produced non-finite state output");

  if (use_initial_state_)
    use_initial_state_ = false;
  else
    parity_ ^= 1;
}

std::string DpdfnetModel::metadata_value(Ort::ModelMetadata &metadata,
                                         const char *key) const {
  auto value = metadata.LookupCustomMetadataMapAllocated(key, allocator_);
  if (!value)
    throw std::runtime_error(
        std::string("DPDFNet ONNX model is missing metadata key: ") + key);
  return value.get();
}

int DpdfnetModel::parse_int(const std::string &value, const char *key) {
  int out = 0;
  const char *begin = value.data();
  const char *end = value.data() + value.size();
  const auto result = std::from_chars(begin, end, out);
  if (result.ec != std::errc() || result.ptr != end)
    throw std::runtime_error(
        std::string("DPDFNet metadata key is not an integer: ") + key);
  return out;
}

std::vector<float> DpdfnetModel::parse_float_list(const std::string &value,
                                                  size_t expected,
                                                  const char *key) {
  std::vector<float> out;
  out.reserve(expected);

  if (value.empty()) {
    if (expected != 0) {
      throw std::runtime_error(
          std::string("DPDFNet metadata key has unexpected value count: ") +
          key);
    }
    return out;
  }

  size_t start = 0;
  while (true) {
    const size_t comma = value.find(',', start);
    const size_t stop = comma == std::string::npos ? value.size() : comma;
    const std::string_view token(value.data() + start, stop - start);

    if (token.empty())
      throw std::runtime_error(
          std::string("DPDFNet metadata key contains an empty float: ") + key);

    float number = 0.0f;
    if (!parse_float(token, number) || !std::isfinite(number) ||
        std::abs(number) > kMaxMetadataFloatMagnitude) {
      throw std::runtime_error(
          std::string("DPDFNet metadata key contains an invalid float: ") +
          key);
    }
    out.push_back(number);

    if (comma == std::string::npos)
      break;
    start = comma + 1;
  }

  if (out.size() != expected) {
    throw std::runtime_error(
        std::string("DPDFNet metadata key has unexpected value count: ") + key);
  }

  return out;
}

bool dpdfnet_ceva_available() {
#ifdef DPDFNET_HAVE_CEVA
  return dpdfnet_cpu_supported() != 0;
#else
  return false;
#endif
}

#ifdef DPDFNET_HAVE_CEVA
namespace {
class CevaModel final : public DpdfnetInference {
public:
  CevaModel(const std::filesystem::path &path, DpdfnetBackend backend)
      : DpdfnetInference(path, backend) {
    const auto id =
        backend == DpdfnetBackend::Ceva2 ? DPDFNET_MODEL_2 : DPDFNET_MODEL_8;
    const auto *info = dpdfnet_get_model_info(id);
    context_.reset(dpdfnet_ceva_create(id));
    if (!context_)
      throw std::runtime_error("could not create the Ceva inference context");

    cpu_optimizations_ = dpdfnet_ceva_cpu_optimizations();
    name_ = info->name;
    sample_rate_ = static_cast<int>(info->sample_rate);
    hop_size_ = static_cast<int>(info->hop_samples);
    freq_bins_ = static_cast<int>(info->spectrum_floats / 2);
    n_fft_ = 2 * (freq_bins_ - 1);
    output_delay_hops_ = 4;
    initial_state_.resize(info->state_floats);
    dpdfnet_init_state(id, initial_state_.data());
    allocate_buffers();
  }

private:
  void run(std::vector<float> &next_state) override {
    // Ceva requires finite input before its activation quantization.
    if (!all_finite(in_spec_))
      throw std::runtime_error("non-finite input to the Ceva model");
    if (dpdfnet_process(context_.get(), in_spec_.data(),
                        recurrent_state().data(), out_spec_.data(),
                        next_state.data()) != 0)
      throw std::runtime_error("Ceva inference failed");
  }

  std::unique_ptr<dpdfnet_model, decltype(&dpdfnet_destroy)> context_{
      nullptr, dpdfnet_destroy};
};
} // namespace
#endif

std::unique_ptr<DpdfnetInference>
create_dpdfnet_model(const std::filesystem::path &path,
                     DpdfnetBackend backend) {
#ifdef DPDFNET_HAVE_CEVA
  if (backend != DpdfnetBackend::Onnx && dpdfnet_ceva_available())
    return std::make_unique<CevaModel>(path, backend);
#else
  (void)backend;
#endif
  return std::make_unique<DpdfnetModel>(path);
}

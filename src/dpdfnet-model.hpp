// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <onnxruntime_cxx_api.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

enum class DpdfnetBackend { Onnx, Ceva2, Ceva8 };

bool dpdfnet_ceva_available();

class DpdfnetInference {
public:
  virtual ~DpdfnetInference() = default;
  DpdfnetInference(const DpdfnetInference &) = delete;
  DpdfnetInference &operator=(const DpdfnetInference &) = delete;

  void reset() noexcept;

  // Run one hop. The caller fills input_spectrum() with the noisy spectrum
  // (interleaved [r,i]), calls enhance(), then reads the enhanced spectrum from
  // output_spectrum(). The recurrent state ping-pongs between preallocated
  // buffers, with an immutable initial state for allocation-free resets.
  void enhance();

  float *input_spectrum() { return in_spec_.data(); }
  float *output_spectrum() { return out_spec_.data(); }
  size_t spectrum_size() const { return in_spec_.size(); }
  const std::vector<float> &recurrent_state() const {
    if (use_initial_state_)
      return initial_state_;
    return parity_ == 0 ? state_a_ : state_b_;
  }

  int sample_rate() const { return sample_rate_; }
  int n_fft() const { return n_fft_; }
  int hop_size() const { return hop_size_; }
  int freq_bins() const { return freq_bins_; }
  int output_delay_hops() const { return output_delay_hops_; }
  const std::string &name() const { return name_; }
  const std::string &profile() const { return profile_; }
  const std::filesystem::path &path() const { return model_path_; }

  DpdfnetBackend backend() const { return backend_; }
  const char *backend_name() const {
    return backend_ == DpdfnetBackend::Onnx ? "ONNX Runtime FP32" : "Ceva W7A8";
  }
  const char *cpu_optimizations() const { return cpu_optimizations_; }

protected:
  DpdfnetInference(const std::filesystem::path &path, DpdfnetBackend backend);
  void allocate_buffers();
  std::filesystem::path model_path_;
  std::vector<float> initial_state_;
  std::vector<float> in_spec_;
  std::vector<float> out_spec_;
  std::vector<float> state_a_;
  std::vector<float> state_b_;
  bool use_initial_state_ = true;
  int parity_ = 0;

  int sample_rate_ = 48000;
  int n_fft_ = 960;
  int hop_size_ = 480;
  int freq_bins_ = 481;
  int output_delay_hops_ = 0;
  std::string name_;
  std::string profile_;
  const char *cpu_optimizations_ = nullptr;

private:
  virtual void run(std::vector<float> &next_state) = 0;
  DpdfnetBackend backend_;
};

std::unique_ptr<DpdfnetInference>
create_dpdfnet_model(const std::filesystem::path &path, DpdfnetBackend backend);

class DpdfnetModel final : public DpdfnetInference {
public:
  explicit DpdfnetModel(const std::filesystem::path &model_path);

  // Sends ONNX Runtime's log messages to a callback instead of stderr. Takes
  // effect only before the first model is created.
  static void set_logger(OrtLoggingFunction logger);

  // Official ONNX Runtime builds for macOS and Linux send telemetry to
  // Microsoft unless ORT_DISABLE_TELEMETRY is set when the first model is
  // created. Sets it to 1 unless it is already set. Returns false if that
  // failed.
  static bool disable_telemetry();

private:
  void run(std::vector<float> &next_state) override;

  // Declared first so it runs before any member calls into ONNX Runtime.
  struct RuntimeCheck {
    RuntimeCheck();
  };

  static Ort::Env &env();

  std::string metadata_value(Ort::ModelMetadata &metadata,
                             const char *key) const;
  static int parse_int(const std::string &value, const char *key);
  static std::vector<float> parse_float_list(const std::string &value,
                                             size_t expected, const char *key);

  RuntimeCheck runtime_check_;
  Ort::AllocatorWithDefaultOptions allocator_;
  Ort::SessionOptions session_options_;
  std::unique_ptr<Ort::Session> session_;
  Ort::MemoryInfo memory_info_{nullptr};

  std::string in_spec_name_;
  std::string in_state_name_;
  std::string out_spec_name_;
  std::string out_state_name_;

  std::vector<int64_t> spec_shape_;
  std::vector<int64_t> state_shape_;

  Ort::Value spec_in_val_{nullptr};
  Ort::Value spec_out_val_{nullptr};
  Ort::Value initial_state_val_{nullptr};
  Ort::Value state_a_val_{nullptr};
  Ort::Value state_b_val_{nullptr};
  std::optional<Ort::IoBinding> binding_initial_;
  std::optional<Ort::IoBinding> binding_a_;
  std::optional<Ort::IoBinding> binding_b_;
};

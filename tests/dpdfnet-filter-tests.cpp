// SPDX-License-Identifier: GPL-2.0-or-later

#include "../src/dpdfnet-processor.hpp"
#include "../src/dpdfnet-settings.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#include <malloc.h>
#endif

// AddressSanitizer brings its own allocator, and mixing it with the
// replacement operators below reports false mismatches. Sanitizer builds
// skip allocation counting and check everything else.
#if defined(__SANITIZE_ADDRESS__)
#define DPDFNET_COUNT_ALLOCATIONS 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DPDFNET_COUNT_ALLOCATIONS 0
#endif
#endif
#ifndef DPDFNET_COUNT_ALLOCATIONS
#define DPDFNET_COUNT_ALLOCATIONS 1
#endif

namespace filter_test_instrumentation {
thread_local bool callback_scope = false;
std::atomic<uint64_t> callback_allocations{0};
std::atomic<uint64_t> callback_deallocations{0};

#ifdef DPDFNET_WRAP_C_ALLOCATIONS
extern "C" {
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t size) {
  if (callback_scope)
    ++callback_allocations;
  return __real_malloc(size);
}
void *__wrap_calloc(size_t count, size_t size) {
  if (callback_scope)
    ++callback_allocations;
  return __real_calloc(count, size);
}
void *__wrap_realloc(void *ptr, size_t size) {
  if (callback_scope)
    ++callback_allocations;
  return __real_realloc(ptr, size);
}
}
#endif

#if DPDFNET_COUNT_ALLOCATIONS
void record_allocation() {
  if (callback_scope)
    callback_allocations.fetch_add(1, std::memory_order_relaxed);
}

void *allocate(size_t size) {
  record_allocation();
#ifdef DPDFNET_WRAP_C_ALLOCATIONS
  if (void *memory = __real_malloc(size ? size : 1))
#else
  if (void *memory = std::malloc(size ? size : 1))
#endif
    return memory;
  throw std::bad_alloc();
}

void *allocate_aligned(size_t size, size_t alignment) {
  record_allocation();
#ifdef _MSC_VER
  if (void *memory = _aligned_malloc(size ? size : 1, alignment))
    return memory;
#else
  void *memory = nullptr;
  if (posix_memalign(&memory, alignment, size ? size : 1) == 0)
    return memory;
#endif
  throw std::bad_alloc();
}

void free_aligned(void *memory) noexcept {
  if (callback_scope && memory)
    ++callback_deallocations;
#ifdef _MSC_VER
  _aligned_free(memory);
#else
  std::free(memory);
#endif
}

void free_memory(void *memory) noexcept {
  if (callback_scope && memory)
    ++callback_deallocations;
  std::free(memory);
}
#endif
} // namespace filter_test_instrumentation

#if DPDFNET_COUNT_ALLOCATIONS
void *operator new(size_t size) {
  return filter_test_instrumentation::allocate(size);
}

void *operator new[](size_t size) {
  return filter_test_instrumentation::allocate(size);
}

void *operator new(size_t size, const std::nothrow_t &) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}

void *operator new[](size_t size, const std::nothrow_t &) noexcept {
  try {
    return ::operator new[](size);
  } catch (...) {
    return nullptr;
  }
}

void *operator new(size_t size, std::align_val_t alignment) {
  return filter_test_instrumentation::allocate_aligned(
      size, static_cast<size_t>(alignment));
}

void *operator new[](size_t size, std::align_val_t alignment) {
  return filter_test_instrumentation::allocate_aligned(
      size, static_cast<size_t>(alignment));
}

void *operator new(size_t size, std::align_val_t alignment,
                   const std::nothrow_t &) noexcept {
  try {
    return ::operator new(size, alignment);
  } catch (...) {
    return nullptr;
  }
}

void *operator new[](size_t size, std::align_val_t alignment,
                     const std::nothrow_t &) noexcept {
  try {
    return ::operator new[](size, alignment);
  } catch (...) {
    return nullptr;
  }
}

void operator delete(void *memory) noexcept {
  filter_test_instrumentation::free_memory(memory);
}
void operator delete[](void *memory) noexcept { ::operator delete(memory); }
void operator delete(void *memory, size_t) noexcept {
  ::operator delete(memory);
}
void operator delete[](void *memory, size_t) noexcept {
  ::operator delete(memory);
}
void operator delete(void *memory, const std::nothrow_t &) noexcept {
  ::operator delete(memory);
}
void operator delete[](void *memory, const std::nothrow_t &) noexcept {
  ::operator delete(memory);
}
void operator delete(void *memory, std::align_val_t) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
void operator delete[](void *memory, std::align_val_t) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
void operator delete(void *memory, size_t, std::align_val_t) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
void operator delete[](void *memory, size_t, std::align_val_t) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
void operator delete(void *memory, std::align_val_t,
                     const std::nothrow_t &) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
void operator delete[](void *memory, std::align_val_t,
                       const std::nothrow_t &) noexcept {
  filter_test_instrumentation::free_aligned(memory);
}
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-dpdfnet", "en-US")

extern struct obs_source_info dpdfnet_filter_info;
extern std::atomic<uint64_t> dpdfnet_test_extra_processing_ns;
extern std::atomic<uint64_t> dpdfnet_test_retry_delay_divisor;
extern std::atomic<uint64_t> dpdfnet_test_worker_passes;
extern std::atomic<bool> dpdfnet_test_fail_next_resampler;

namespace {
constexpr const char *TEST_SOURCE_ID = "dpdfnet_filter_test_source";
constexpr const char *BARRIER_FILTER_ID = "dpdfnet_filter_test_barrier";
constexpr uint32_t SAMPLE_RATE = 48000;
constexpr uint32_t PACKET_FRAMES = 480;
constexpr uint64_t PACKET_DURATION_NS = 10000000;
constexpr size_t SNAPSHOT_SAMPLES = 32;

class TestFailure : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

void require(bool condition, const std::string &message) {
  if (!condition)
    throw TestFailure(message);
}

class CallbackScope {
public:
  CallbackScope() { filter_test_instrumentation::callback_scope = true; }
  ~CallbackScope() { filter_test_instrumentation::callback_scope = false; }

  CallbackScope(const CallbackScope &) = delete;
  CallbackScope &operator=(const CallbackScope &) = delete;
};

// Counts logs written on the audio callback. Install it before obs_startup,
// like LogCapture.
class CallbackLogProbe {
public:
  CallbackLogProbe() {
    base_get_log_handler(&previous_handler_, &previous_parameter_);
    base_set_log_handler(handle_log, this);
  }

  ~CallbackLogProbe() {
    base_set_log_handler(previous_handler_, previous_parameter_);
  }

  CallbackLogProbe(const CallbackLogProbe &) = delete;
  CallbackLogProbe &operator=(const CallbackLogProbe &) = delete;

  uint64_t synchronous_logs() const {
    return synchronous_logs_.load(std::memory_order_relaxed);
  }

private:
  static void handle_log(int level, const char *message, va_list arguments,
                         void *parameter) {
    auto *probe = static_cast<CallbackLogProbe *>(parameter);
    if (filter_test_instrumentation::callback_scope) {
      probe->synchronous_logs_.fetch_add(1, std::memory_order_relaxed);
    }
    if (probe->previous_handler_) {
      probe->previous_handler_(level, message, arguments,
                               probe->previous_parameter_);
    }
  }

  log_handler_t previous_handler_ = nullptr;
  void *previous_parameter_ = nullptr;
  std::atomic<uint64_t> synchronous_logs_{0};
};

// Collects every log line, including ones libobs writes from other threads.
// Install it before obs_startup: libobs publishes the handler through plain
// globals, so only threads started afterwards are ordered after it.
class LogCapture {
public:
  LogCapture() {
    base_get_log_handler(&previous_handler_, &previous_parameter_);
    base_set_log_handler(handle_log, this);
  }

  ~LogCapture() {
    base_set_log_handler(previous_handler_, previous_parameter_);
  }

  LogCapture(const LogCapture &) = delete;
  LogCapture &operator=(const LogCapture &) = delete;

  size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lines_.size();
  }

  // Whether a line logged at or after index `from` contains `text`.
  bool contains(const std::string &text, size_t from) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(lines_.begin() + static_cast<std::ptrdiff_t>(
                                            std::min(from, lines_.size())),
                       lines_.end(), [&](const std::string &line) {
                         return line.find(text) != std::string::npos;
                       });
  }

private:
  static void handle_log(int level, const char *message, va_list arguments,
                         void *parameter) {
    auto *capture = static_cast<LogCapture *>(parameter);
    char line[1024];
    va_list copy;
    va_copy(copy, arguments);
    std::vsnprintf(line, sizeof(line), message, copy);
    va_end(copy);
    {
      std::lock_guard<std::mutex> lock(capture->mutex_);
      capture->lines_.emplace_back(line);
    }
    if (capture->previous_handler_) {
      capture->previous_handler_(level, message, arguments,
                                 capture->previous_parameter_);
    }
  }

  log_handler_t previous_handler_ = nullptr;
  void *previous_parameter_ = nullptr;
  mutable std::mutex mutex_;
  std::vector<std::string> lines_;
};

class ObsData {
public:
  ObsData() : data_(obs_data_create()) {
    if (!data_)
      throw TestFailure("obs_data_create failed");
  }
  ~ObsData() { obs_data_release(data_); }

  ObsData(const ObsData &) = delete;
  ObsData &operator=(const ObsData &) = delete;

  operator obs_data_t *() const { return data_; }

private:
  obs_data_t *data_ = nullptr;
};

class ObsSource {
public:
  explicit ObsSource(obs_source_t *source) : source_(source) {
    if (!source_)
      throw TestFailure("obs_source_create_private failed");
  }
  ~ObsSource() { obs_source_release(source_); }

  ObsSource(const ObsSource &) = delete;
  ObsSource &operator=(const ObsSource &) = delete;

  operator obs_source_t *() const { return source_; }

private:
  obs_source_t *source_ = nullptr;
};

class ObsProperties {
public:
  explicit ObsProperties(obs_properties_t *properties)
      : properties_(properties) {
    if (!properties_)
      throw TestFailure("get_properties returned null");
  }
  ~ObsProperties() { obs_properties_destroy(properties_); }

  ObsProperties(const ObsProperties &) = delete;
  ObsProperties &operator=(const ObsProperties &) = delete;

  operator obs_properties_t *() const { return properties_; }

private:
  obs_properties_t *properties_ = nullptr;
};

class DirectFilter {
public:
  DirectFilter(obs_data_t *settings, obs_source_t *source)
      : data_(dpdfnet_filter_info.create(settings, source)) {
    if (!data_)
      throw TestFailure("DPDFNet filter create callback returned null");
  }
  ~DirectFilter() { dpdfnet_filter_info.destroy(data_); }

  DirectFilter(const DirectFilter &) = delete;
  DirectFilter &operator=(const DirectFilter &) = delete;

  void *get() const { return data_; }

private:
  void *data_ = nullptr;
};

void configure_custom_model(obs_data_t *settings,
                            const std::string &model_path) {
  dpdfnet_filter_info.get_defaults(settings);
  obs_data_set_string(settings, "model_selection", DPDFNET_MODEL_CUSTOM);
  obs_data_set_string(settings, "model_path", model_path.c_str());
  obs_data_set_int(settings, "input_channel", 0);
  obs_data_set_double(settings, "attenuation_limit_db", 24.0);
  obs_data_set_double(settings, "wet_mix", 100.0);
  obs_data_set_double(settings, "output_gain_db", 0.0);
  obs_data_set_bool(settings, "bypass", false);
}

void reset_audio(enum speaker_layout speakers,
                 uint32_t sample_rate = SAMPLE_RATE) {
  struct obs_audio_info info = {};
  info.samples_per_sec = sample_rate;
  info.speakers = speakers;
  require(obs_reset_audio(&info), "obs_reset_audio failed");
}

const char *test_source_name(void *) { return "DPDFNet filter test source"; }

char test_source_token;

void *test_source_create(obs_data_t *, obs_source_t *) {
  return &test_source_token;
}

void test_source_destroy(void *) {}

struct BarrierState {
  std::mutex mutex;
  std::condition_variable condition;
  bool armed = false;
  bool entered = false;
  bool release = false;
  bool audio_valid = true;
  uint32_t frames = 0;
  std::array<const float *, 2> planes = {};
  std::array<std::array<float, SNAPSHOT_SAMPLES>, 2> samples = {};
};

BarrierState *active_barrier = nullptr;

const char *barrier_filter_name(void *) {
  return "DPDFNet filter test barrier";
}

void *barrier_filter_create(obs_data_t *, obs_source_t *) {
  return active_barrier;
}

void barrier_filter_destroy(void *) {}

struct obs_audio_data *barrier_filter_audio(void *data,
                                            struct obs_audio_data *audio) {
  auto *barrier = static_cast<BarrierState *>(data);
  std::unique_lock<std::mutex> lock(barrier->mutex);
  if (!barrier->armed)
    return audio;

  barrier->armed = false;
  barrier->entered = true;
  barrier->frames = audio ? audio->frames : 0;
  const size_t count =
      std::min<size_t>(barrier->frames, barrier->samples[0].size());
  for (size_t channel = 0; channel < barrier->planes.size(); ++channel) {
    barrier->planes[channel] =
        audio ? reinterpret_cast<const float *>(audio->data[channel]) : nullptr;
    if (!barrier->planes[channel]) {
      barrier->audio_valid = false;
      continue;
    }
    std::copy_n(barrier->planes[channel], count,
                barrier->samples[channel].begin());
  }
  barrier->condition.notify_all();
  barrier->condition.wait(lock, [barrier] { return barrier->release; });

  for (size_t channel = 0; channel < barrier->planes.size(); ++channel) {
    if (!barrier->planes[channel] ||
        !std::equal(barrier->samples[channel].begin(),
                    barrier->samples[channel].begin() + count,
                    barrier->planes[channel])) {
      barrier->audio_valid = false;
    }
  }
  return audio;
}

struct obs_source_info make_test_source_info() {
  struct obs_source_info info = {};
  info.id = TEST_SOURCE_ID;
  info.type = OBS_SOURCE_TYPE_INPUT;
  info.output_flags = OBS_SOURCE_AUDIO;
  info.get_name = test_source_name;
  info.create = test_source_create;
  info.destroy = test_source_destroy;
  return info;
}

struct obs_source_info make_barrier_filter_info() {
  struct obs_source_info info = {};
  info.id = BARRIER_FILTER_ID;
  info.type = OBS_SOURCE_TYPE_FILTER;
  info.output_flags = OBS_SOURCE_AUDIO;
  info.get_name = barrier_filter_name;
  info.create = barrier_filter_create;
  info.destroy = barrier_filter_destroy;
  info.filter_audio = barrier_filter_audio;
  return info;
}

struct PacketStorage {
  std::array<float, PACKET_FRAMES> left = {};
  std::array<float, PACKET_FRAMES> right = {};

  PacketStorage() {
    for (size_t i = 0; i < left.size(); ++i) {
      const float phase = static_cast<float>(i) / SAMPLE_RATE;
      left[i] =
          0.3f * std::sin(2.0f * 3.14159265358979323846f * 440.0f * phase);
      right[i] =
          0.2f * std::sin(2.0f * 3.14159265358979323846f * 660.0f * phase);
    }
  }

  struct obs_audio_data direct_packet(uint64_t timestamp) {
    struct obs_audio_data audio = {};
    audio.data[0] = reinterpret_cast<uint8_t *>(left.data());
    audio.data[1] = reinterpret_cast<uint8_t *>(right.data());
    audio.frames = PACKET_FRAMES;
    audio.timestamp = timestamp;
    return audio;
  }

  struct obs_source_audio source_packet(uint64_t timestamp) {
    struct obs_source_audio audio = {};
    audio.data[0] = reinterpret_cast<const uint8_t *>(left.data());
    audio.data[1] = reinterpret_cast<const uint8_t *>(right.data());
    audio.frames = PACKET_FRAMES;
    audio.speakers = SPEAKERS_STEREO;
    audio.format = AUDIO_FORMAT_FLOAT_PLANAR;
    audio.samples_per_sec = SAMPLE_RATE;
    audio.timestamp = timestamp;
    return audio;
  }
};

struct obs_audio_data *wait_for_processed_audio(void *filter,
                                                PacketStorage &storage,
                                                uint64_t start_timestamp) {
  for (uint64_t packet = 0; packet < 64; ++packet) {
    struct obs_audio_data input =
        storage.direct_packet(start_timestamp + packet * PACKET_DURATION_NS);
    struct obs_audio_data *output =
        dpdfnet_filter_info.filter_audio(filter, &input);
    if (output && output != &input)
      return output;
  }
  throw TestFailure("filter produced no processed packet after 64 callbacks");
}

void verify_status_property(obs_properties_t *properties) {
  obs_property_t *summary = obs_properties_get(properties, "status_summary");
  require(summary != nullptr, "status summary is missing");
  const char *summary_description = obs_property_description(summary);
  require(summary_description &&
              std::string(summary_description).rfind("Active\n", 0) == 0,
          "status summary does not lead with the active state");

  obs_property_t *status = obs_properties_get(properties, "status_info");
  require(status != nullptr, "status property is missing");
  const char *description = obs_property_description(status);
  require(description &&
              std::string(description).find("ms hop") != std::string::npos,
          "status details do not report the active model");
}

// Only meaningful before any audio callbacks have run.
void verify_no_processing_load(obs_properties_t *properties) {
  obs_property_t *summary = obs_properties_get(properties, "status_summary");
  const char *description =
      summary ? obs_property_description(summary) : nullptr;
  require(description && std::string(description).find("% processing load") ==
                             std::string::npos,
          "status reports a processing load before any audio was processed");
}

void verify_properties_layout(obs_properties_t *properties,
                              obs_data_t *settings) {
  constexpr std::array<const char *, 4> root_order = {
      "status_group", "processing_group", "diagnostics_group", "version_info"};
  obs_property_t *root_property = obs_properties_first(properties);
  for (const char *expected : root_order) {
    require(root_property != nullptr, "settings layout is missing a root row");
    require(std::string(obs_property_name(root_property)) == expected,
            "settings layout root rows are in the wrong order");
    obs_property_next(&root_property);
  }
  require(root_property == nullptr,
          "settings layout contains an unexpected root row");

  obs_property_t *status_group = obs_properties_get(properties, "status_group");
  obs_property_t *processing_group =
      obs_properties_get(properties, "processing_group");
  obs_property_t *diagnostics_group =
      obs_properties_get(properties, "diagnostics_group");
  require(status_group &&
              obs_property_get_type(status_group) == OBS_PROPERTY_GROUP &&
              obs_property_group_type(status_group) == OBS_GROUP_NORMAL &&
              obs_properties_get(obs_property_group_content(status_group),
                                 "status_summary") != nullptr,
          "status line is not in its own normal group");
  obs_property_t *refresh = obs_properties_get(
      obs_property_group_content(status_group), "refresh_status");
  require(refresh && obs_property_visible(refresh),
          "Refresh is not available beside the status");
  require(processing_group &&
              obs_property_get_type(processing_group) == OBS_PROPERTY_GROUP &&
              obs_property_group_type(processing_group) == OBS_GROUP_NORMAL,
          "processing controls are not in a normal group");
  require(diagnostics_group &&
              obs_property_get_type(diagnostics_group) == OBS_PROPERTY_GROUP &&
              obs_property_group_type(diagnostics_group) == OBS_GROUP_NORMAL,
          "diagnostics controls are not in a normal group");

  obs_properties_t *processing = obs_property_group_content(processing_group);
  obs_properties_t *diagnostics = obs_property_group_content(diagnostics_group);
  for (const char *name :
       {"model_selection", "model_path", "fast_mode", "input_channel",
        "attenuation_limit_db", "wet_mix", "output_gain_db", "bypass"}) {
    require(obs_properties_get(processing, name) != nullptr,
            "processing group is missing a control");
  }
  for (const char *name : {"show_details", "status_info", "reset_state"}) {
    require(obs_properties_get(diagnostics, name) != nullptr,
            "diagnostics group is missing a control");
  }
  const bool show_details = obs_data_get_bool(settings, "show_details");
  require(obs_property_visible(
              obs_properties_get(diagnostics, "status_info")) == show_details,
          "diagnostics details visibility does not follow Show details");

  for (const char *name :
       {"model_selection", "model_path", "fast_mode", "input_channel",
        "attenuation_limit_db", "wet_mix", "output_gain_db", "bypass",
        "show_details", "refresh_status", "reset_state"}) {
    obs_property_t *property = obs_properties_get(properties, name);
    const char *tooltip =
        property ? obs_property_long_description(property) : nullptr;
    require(tooltip && *tooltip, "settings control is missing its help text");
  }

  require(!obs_data_has_user_value(settings, "status_group") &&
              !obs_data_has_user_value(settings, "processing_group") &&
              !obs_data_has_user_value(settings, "diagnostics_group") &&
              !obs_data_has_user_value(settings, "status_summary"),
          "UI-only layout properties leaked into saved settings");
}

void test_backend_switch(const std::filesystem::path &quality_model,
                         const LogCapture &logs) {
  const auto log_start = logs.size();
  ObsData settings;
  dpdfnet_filter_info.get_defaults(settings);
  ObsSource source(
      obs_source_create_private(TEST_SOURCE_ID, "backend owner", settings));
  DirectFilter filter(settings, source);
  const bool available = dpdfnet_ceva_available();
  const auto check = [&](const char *backend, bool custom = false) {
    ObsProperties props(dpdfnet_filter_info.get_properties(filter.get()));
    const std::string summary =
        obs_property_description(obs_properties_get(props, "status_summary"));
    const std::string details =
        obs_property_description(obs_properties_get(props, "status_info"));
    require(summary.rfind("Active\n", 0) == 0 &&
                summary.find(backend) == std::string::npos &&
                details.find(std::string("\nBackend: ") + backend + "\n") !=
                    std::string::npos,
            "wrong active backend: " + summary + "\n" + details);
    require(obs_property_visible(obs_properties_get(props, "fast_mode")) ==
                (available && !custom),
            "faster processing is not offered exactly when it can be used");
  };
  require(obs_data_get_bool(settings, "fast_mode"),
          "faster processing is not on by default");
  check(available ? "Ceva W7A8" : "ONNX Runtime FP32");
  const char *unavailable =
#ifdef DPDFNET_HAVE_CEVA
      "Faster processing unavailable on this CPU";
#else
      "Faster processing unavailable in this build";
#endif
  require(logs.contains(available ? "Faster processing on" : unavailable,
                        log_start),
          "settings did not log faster processing availability");
  PacketStorage storage;
  uint64_t input_index = 0;
  for (const char *selection : {DPDFNET_MODEL_LOW_CPU, DPDFNET_MODEL_QUALITY}) {
    obs_data_set_string(settings, "model_selection", selection);
    dpdfnet_filter_info.update(filter.get(), settings);
    check(available ? "Ceva W7A8" : "ONNX Runtime FP32");
    const auto before =
        filter_test_instrumentation::callback_allocations.load();
    const auto before_free =
        filter_test_instrumentation::callback_deallocations.load();
    for (int i = 0; i < 60; ++i, ++input_index) {
      if (i == 15 || i == 18 || i == 28 || i == 45) {
        obs_data_set_bool(settings, "fast_mode", i == 18 || i == 45);
        dpdfnet_filter_info.update(filter.get(), settings);
      }
      if (i == 20) {
        obs_data_set_double(settings, "wet_mix", 50.0);
        dpdfnet_filter_info.update(filter.get(), settings);
      }
      auto packet = storage.direct_packet(1'000'000'000 +
                                          input_index * PACKET_DURATION_NS);
      obs_audio_data *out;
      {
        CallbackScope scope;
        out = dpdfnet_filter_info.filter_audio(filter.get(), &packet);
      }
      // The 50 ms delay, after the 80 ms held back for OBS to place the start.
      if (input_index >= 13)
        require(out && out != &packet && out->frames == PACKET_FRAMES &&
                    out->timestamp == packet.timestamp - 5 * PACKET_DURATION_NS,
                "live engine or model switch lost audio");
    }
    require(filter_test_instrumentation::callback_allocations.load() == before,
            "bundled backend allocated on the audio callback");
    require(filter_test_instrumentation::callback_deallocations.load() ==
                before_free,
            "model switch freed storage on the audio callback");
  }
  // Same path, explicitly selected as custom. It must load the ONNX file.
  obs_data_set_string(settings, "model_selection", DPDFNET_MODEL_CUSTOM);
  obs_data_set_string(settings, "model_path", quality_model.u8string().c_str());
  dpdfnet_filter_info.update(filter.get(), settings);
  check("ONNX Runtime FP32", true);
  require(logs.contains("Faster processing unavailable for custom models",
                        log_start),
          "settings did not explain the custom model backend");
  obs_data_set_string(settings, "model_selection", DPDFNET_MODEL_QUALITY);
  dpdfnet_filter_info.update(filter.get(), settings);
  check(available ? "Ceva W7A8" : "ONNX Runtime FP32");
  obs_data_set_bool(settings, "fast_mode", false);
  dpdfnet_filter_info.update(filter.get(), settings);
  check("ONNX Runtime FP32");
  if (available)
    require(logs.contains("Faster processing off", log_start),
            "settings did not log the disabled choice");

  // Switch just before overload. The retiring model, including a callback
  // that runs both engines, must not spend the new model's budget.
  {
    ObsProperties props(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *reset = obs_properties_get(props, "reset_state");
    require(reset && obs_property_button_clicked(reset, nullptr),
            "could not reset before testing overload during a switch");
  }
  const auto feed = [&](uint32_t hops) {
    obs_audio_data packet{};
    packet.frames = hops * PACKET_FRAMES;
    packet.timestamp = 1'000'000'000 + input_index * PACKET_DURATION_NS;
    input_index += hops;
    dpdfnet_filter_info.filter_audio(filter.get(), &packet);
  };
  const auto status = [&] {
    ObsProperties props(dpdfnet_filter_info.get_properties(filter.get()));
    std::string text =
        obs_property_description(obs_properties_get(props, "status_summary"));
    return text + "\n" +
           obs_property_description(obs_properties_get(props, "status_info"));
  };
  const auto require_fresh = [&] {
    const auto text = status();
    require(text.rfind("Active\n", 0) == 0 &&
                text.find("Worst callback") == std::string::npos &&
                text.find("% processing load") == std::string::npos,
            "the selected model inherited the old model's overload or timings");
  };
  dpdfnet_test_extra_processing_ns = 30'000'000;
  for (int i = 0; i < 46; ++i)
    feed(1);
  obs_data_set_string(settings, "model_selection", DPDFNET_MODEL_LOW_CPU);
  obs_data_set_bool(settings, "fast_mode", true);
  dpdfnet_filter_info.update(filter.get(), settings);
  require_fresh();
  for (int i = 0; i < 8; ++i)
    feed(1);
  require_fresh();
  dpdfnet_test_extra_processing_ns = 120'000'000;
  // The first hop is old. The guard and load meter get the three new hops.
  feed(4);
  const auto mixed = status();
  require(mixed.find("% processing load") != std::string::npos &&
              mixed.find("Worst callback") == std::string::npos,
          "mixed callback was not measured from the handoff");
  dpdfnet_test_extra_processing_ns = 30'000'000;
  feed(1);
  require(status().find(" of 1 missed the deadline") != std::string::npos,
          "the first callback running only the new model was not timed");
  for (int i = 4; i < 49; ++i)
    feed(1);
  require(status().rfind("Active\n", 0) == 0,
          "old overload debt paused the replacement early");
  feed(1);
  dpdfnet_test_extra_processing_ns = 0;
  require(status().rfind("Paused\n", 0) == 0,
          "the new model did not pause after its own sustained overload");
}

void test_prepared_cold_changes(const std::filesystem::path &fixtures) {
  const auto delayed = (fixtures / "valid_delayed_identity.onnx").string();
  for (int change = 0; change < 3; ++change) {
    DpdfnetProcessor processor;
    processor.set_format(48000, 2);
    processor.replace_model(prepare_dpdfnet_model(delayed));
    uint64_t sent = 0;
    auto feed = [&](uint32_t frames) {
      DpdfnetAudioPacket packet;
      packet.frames = frames;
      packet.timestamp = 1'000'000'000 + sent * 1'000'000'000 / 48000;
      sent += frames;
      processor.process(packet);
    };
    feed(1);
    processor.reset_state();
    feed(480);
    DpdfnetBoundaryStorage spare;
    spare.prepare(processor.boundary_growth());
    // Another callback can enlarge the pending tail during preparation.
    feed(480);
    require(!spare.fits(processor.boundary_growth()),
            "cold change did not outgrow its first storage estimate");
    spare.prepare(processor.boundary_growth());

    DpdfnetModelBundle replacement, retired;
    if (change == 2)
      replacement =
          prepare_dpdfnet_model((fixtures / "valid_identity.onnx").string());
    DpdfnetControls controls;
    controls.input_channel = 1;
    controls.bypass = true;
    const auto allocations =
        filter_test_instrumentation::callback_allocations.load();
    const auto frees =
        filter_test_instrumentation::callback_deallocations.load();
    {
      // These are the settings operations performed under the audio mutex.
      CallbackScope scope;
      if (change == 0)
        processor.reset_state(&spare);
      else if (change == 1)
        processor.set_controls(controls, &spare);
      else
        retired = processor.replace_model(std::move(replacement), &spare);
    }
    require(filter_test_instrumentation::callback_allocations.load() ==
                    allocations &&
                filter_test_instrumentation::callback_deallocations.load() ==
                    frees,
            "cold change allocated or freed storage inside the audio lock");
    require(spare.audio[0].size() == DPDFNET_MAX_REALTIME_PACKET_FRAMES + 1,
            "cold change did not return the displaced storage");
  }
}

void test_empty_custom_model_error() {
  ObsData settings;
  configure_custom_model(settings, "");
  ObsSource source(obs_source_create_private(
      TEST_SOURCE_ID, "empty custom model owner", settings));
  DirectFilter filter(settings, source);

  const auto require_cached_error = [&] {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *status = obs_properties_get(properties, "status_info");
    require(status != nullptr, "empty custom model status is missing");
    const char *description = obs_property_description(status);
    require(description && std::string(description)
                                   .find("no custom ONNX model was selected") !=
                               std::string::npos,
            "empty custom model error was not retained in status");
  };

  require_cached_error();
  dpdfnet_filter_info.update(filter.get(), settings);
  require_cached_error();
}

void test_direct_callbacks(const std::string &model_path,
                           const CallbackLogProbe &log_probe) {
  ObsData settings;
  configure_custom_model(settings, model_path);
  ObsSource source(obs_source_create_private(TEST_SOURCE_ID,
                                             "direct filter owner", settings));
  DirectFilter filter(settings, source);

  {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *model_path_property =
        obs_properties_get(properties, "model_path");
    require(model_path_property && obs_property_visible(model_path_property),
            "custom model path property is not visible");

    obs_property_t *selection =
        obs_properties_get(properties, "model_selection");
    require(selection && obs_property_modified(selection, settings),
            "model selection modified callback did not request a refresh");
    require(obs_property_visible(model_path_property),
            "custom model path was hidden after the modified callback");

    verify_properties_layout(properties, settings);
    verify_status_property(properties);
    verify_no_processing_load(properties);
    obs_property_t *details_toggle =
        obs_properties_get(properties, "show_details");
    obs_property_t *details = obs_properties_get(properties, "status_info");
    require(details_toggle && details && !obs_property_visible(details),
            "diagnostics details are visible before Show details is on");
    obs_data_set_bool(settings, "show_details", true);
    require(obs_property_modified(details_toggle, settings) &&
                obs_property_visible(details) &&
                obs_property_visible(
                    obs_properties_get(properties, "refresh_status")),
            "Show details did not reveal the diagnostics details");
    obs_data_set_bool(settings, "show_details", false);
    require(obs_property_modified(details_toggle, settings) &&
                !obs_property_visible(details) &&
                obs_property_visible(
                    obs_properties_get(properties, "refresh_status")),
            "Show details did not hide the diagnostics details again");
    obs_property_t *refresh = obs_properties_get(properties, "refresh_status");
    require(refresh && obs_property_button_clicked(refresh, nullptr),
            "Refresh button callback failed");
    verify_status_property(properties);

    obs_property_t *reset = obs_properties_get(properties, "reset_state");
    require(reset && obs_property_button_clicked(reset, nullptr),
            "Reset button callback failed");
    verify_status_property(properties);

    // OBS updates the source before running a property's modified callback.
    obs_property_t *bypass = obs_properties_get(properties, "bypass");
    obs_data_set_bool(settings, "bypass", true);
    dpdfnet_filter_info.update(filter.get(), settings);
    require(bypass && obs_property_modified(bypass, settings),
            "bypass change did not request a status redraw");
    const char *bypass_summary = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    require(bypass_summary &&
                std::string(bypass_summary).rfind("Bypass\n", 0) == 0,
            "status did not follow the bypass change");
    obs_data_set_bool(settings, "bypass", false);
    dpdfnet_filter_info.update(filter.get(), settings);
    require(obs_property_modified(bypass, settings),
            "clearing bypass did not request a status redraw");
    verify_status_property(properties);
  }

  obs_source_set_enabled(source, false);
  obs_source_set_enabled(source, true);
  require(obs_source_enabled(source), "source did not return to enabled state");

  PacketStorage storage;
  struct obs_audio_data *output =
      wait_for_processed_audio(filter.get(), storage, 1000000000ULL);
  require(output->frames > 0 && output->data[0] && output->data[1],
          "processed callback returned incomplete audio");

  {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    const char *summary = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    require(summary && std::string(summary).find("% processing load") !=
                           std::string::npos,
            "status does not report the processing load after audio was "
            "processed");
  }

  const struct obs_audio_data published = *output;
  const size_t frames = published.frames;
  std::array<std::vector<float>, 2> snapshot;
  for (size_t channel = 0; channel < snapshot.size(); ++channel) {
    const float *plane =
        reinterpret_cast<const float *>(published.data[channel]);
    snapshot[channel].assign(plane, plane + frames);
  }

  reset_audio(SPEAKERS_7POINT1);
  dpdfnet_filter_info.update(filter.get(), settings);

  // Reuse likely freed, ring-sized blocks before reading the published packet.
  // A conforming filter keeps that packet alive until the next audio callback,
  // regardless of settings or OBS-format updates in between.
  std::vector<std::vector<float>> allocation_churn;
  allocation_churn.reserve(64);
  for (size_t i = 0; i < 64; ++i)
    allocation_churn.emplace_back(16384, 1000.0f + static_cast<float>(i));

  require(output->frames == published.frames &&
              output->timestamp == published.timestamp,
          "intervening update mutated the published audio descriptor");
  for (size_t channel = 0; channel < snapshot.size(); ++channel) {
    require(output->data[channel] == published.data[channel],
            "intervening update replaced a published audio pointer");
    const float *plane =
        reinterpret_cast<const float *>(published.data[channel]);
    require(
        std::equal(snapshot[channel].begin(), snapshot[channel].end(), plane),
        "intervening update invalidated published audio samples");
  }

  reset_audio(SPEAKERS_STEREO);
  dpdfnet_filter_info.update(filter.get(), settings);
  (void)wait_for_processed_audio(filter.get(), storage, 3000000000ULL);

  constexpr uint64_t steady_start = 4000000000ULL;
  for (uint64_t packet = 0; packet < 8; ++packet) {
    struct obs_audio_data input =
        storage.direct_packet(steady_start + packet * PACKET_DURATION_NS);
    (void)dpdfnet_filter_info.filter_audio(filter.get(), &input);
  }
  // 4.5 s of callbacks, so the load meter's 4 s window rolls over inside
  // the scope too.
  constexpr uint64_t steady_packets = 450;
  const uint64_t steady_allocations_before =
      filter_test_instrumentation::callback_allocations.load(
          std::memory_order_relaxed);
  uint64_t steady_processed = 0;
  for (uint64_t packet = 8; packet < 8 + steady_packets; ++packet) {
    struct obs_audio_data steady =
        storage.direct_packet(steady_start + packet * PACKET_DURATION_NS);
    struct obs_audio_data *steady_output = nullptr;
    {
      CallbackScope callback_scope;
      steady_output = dpdfnet_filter_info.filter_audio(filter.get(), &steady);
    }
    if (steady_output && steady_output != &steady)
      ++steady_processed;
  }
  require(steady_processed == steady_packets,
          "steady-state callbacks did not all produce processed audio");
  require(filter_test_instrumentation::callback_allocations.load(
              std::memory_order_relaxed) == steady_allocations_before,
          "steady-state processing allocated on the audio callback");

  // Reset clears the timing epoch, so the meter disappears until new audio is
  // processed.
  {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *reset = obs_properties_get(properties, "reset_state");
    require(reset && obs_property_button_clicked(reset, nullptr),
            "post-audio reset failed");
    const char *summary = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    require(summary && std::string(summary).find("% processing load") ==
                           std::string::npos,
            "reset did not clear the processing load");
  }

  constexpr float levels[] = {0.025f, -0.025f};
  std::array<std::vector<float>, 2> oversized_storage;
  struct obs_audio_data oversized = {};
  oversized.frames = DPDFNET_MAX_REALTIME_PACKET_FRAMES + 1;
  for (size_t ch = 0; ch < oversized_storage.size(); ++ch) {
    oversized_storage[ch].assign(oversized.frames, levels[ch]);
    oversized.data[ch] =
        reinterpret_cast<uint8_t *>(oversized_storage[ch].data());
  }
  oversized.timestamp =
      steady_start + (8 + steady_packets) * PACKET_DURATION_NS;
  const uint64_t oversized_allocations_before =
      filter_test_instrumentation::callback_allocations.load(
          std::memory_order_relaxed);
  const uint64_t oversized_logs_before = log_probe.synchronous_logs();
  struct obs_audio_data *oversized_output = nullptr;
  {
    CallbackScope callback_scope;
    oversized_output =
        dpdfnet_filter_info.filter_audio(filter.get(), &oversized);
  }
  require(oversized_output && oversized_output->frames == oversized.frames &&
              oversized_output->timestamp == oversized.timestamp - 50'000'000 &&
              oversized_output->data[0] == oversized.data[0] &&
              oversized_output->data[1] == oversized.data[1],
          "oversized callback did not preserve the delay in place");
  for (size_t ch = 0; ch < oversized_storage.size(); ++ch) {
    const auto &plane = oversized_storage[ch];
    for (size_t i = 0; i < plane.size(); ++i)
      require(plane[i] == (i < 2400 ? 0.0f : levels[ch]),
              "oversized callback lost the reset silence or original audio");
  }
  require(filter_test_instrumentation::callback_allocations.load(
              std::memory_order_relaxed) == oversized_allocations_before,
          "oversized callback allocated on the audio callback");
  require(log_probe.synchronous_logs() == oversized_logs_before,
          "oversized callback logged synchronously on the audio callback");
  {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *status = obs_properties_get(properties, "status_info");
    const char *description =
        status ? obs_property_description(status) : nullptr;
    require(description &&
                std::string(description).find("8192-frame realtime limit") !=
                    std::string::npos,
            "oversized callback was not retained in filter diagnostics");
  }

  reset_audio(SPEAKERS_STEREO, 44100);
  struct obs_audio_data mismatch = storage.direct_packet(5000000000ULL);
  const uint64_t allocations_before =
      filter_test_instrumentation::callback_allocations.load(
          std::memory_order_relaxed);
  const uint64_t logs_before = log_probe.synchronous_logs();
  {
    CallbackScope callback_scope;
    (void)dpdfnet_filter_info.filter_audio(filter.get(), &mismatch);
  }
  const uint64_t allocations_after =
      filter_test_instrumentation::callback_allocations.load(
          std::memory_order_relaxed);
  require(allocations_after == allocations_before,
          "sample-rate transition allocated on the audio callback");
  require(log_probe.synchronous_logs() == logs_before,
          "sample-rate mismatch logged synchronously on the audio callback");

  reset_audio(SPEAKERS_STEREO);
  dpdfnet_filter_info.update(filter.get(), settings);
}

// A callback whose first inference fails processes no hop, but the time it
// spent still counts toward processing load.
void test_failed_inference_counts_toward_load(
    const std::filesystem::path &fixtures, const LogCapture &logs) {
  const size_t first_line = logs.size();
  {
    ObsData settings;
    configure_custom_model(
        settings,
        (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
    ObsSource source(obs_source_create_private(
        TEST_SOURCE_ID, "failed inference owner", settings));
    DirectFilter filter(settings, source);
    PacketStorage storage;
    for (uint64_t packet = 0; packet < 2; ++packet) {
      struct obs_audio_data input =
          storage.direct_packet(1000000000ULL + packet * PACKET_DURATION_NS);
      (void)dpdfnet_filter_info.filter_audio(filter.get(), &input);
    }
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    const char *summary = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    require(summary && std::string(summary).find("processing error") !=
                           std::string::npos,
            "runtime-failure model did not fail its first inference");
  }
  // The filter logs its load epoch when it is destroyed.
  require(logs.contains("active-processing load epoch", first_line),
          "failed inference was left out of processing load");
}

void count_property_update(void *data, calldata_t *) {
  static_cast<std::atomic<uint64_t> *>(data)->fetch_add(
      1, std::memory_order_relaxed);
}

template <typename Condition>
bool eventually(const Condition &condition, int attempts = 1000) {
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (condition())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

void test_status_transitions(const std::filesystem::path &fixtures) {
  for (bool failing_model : {false, true}) {
    ObsData settings;
    configure_custom_model(
        settings, (fixtures / (failing_model
                                   ? "runtime_nonfinite_spectrum_output.onnx"
                                   : "valid_identity.onnx"))
                      .string());
    ObsSource source(obs_source_create_private(TEST_SOURCE_ID,
                                               "status owner", settings));
    std::atomic<uint64_t> property_updates{0};
    signal_handler_t *signals = obs_source_get_signal_handler(source);
    signal_handler_connect(signals, "update_properties", count_property_update,
                           &property_updates);
    struct Disconnect {
      signal_handler_t *signals;
      std::atomic<uint64_t> *counter;
      ~Disconnect() {
        signal_handler_disconnect(signals, "update_properties",
                                  count_property_update, counter);
      }
    } disconnect{signals, &property_updates};
    DirectFilter filter(settings, source);
    const auto summary = [&] {
      ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
      return std::string(obs_property_description(
          obs_properties_get(properties, "status_summary")));
    };
    require(summary().rfind("Active\n", 0) == 0,
            "status test did not start active");

    if (failing_model) {
      PacketStorage storage;
      for (uint64_t packet = 0; packet < 2; ++packet) {
        auto input = storage.direct_packet(1000000000ULL +
                                            packet * PACKET_DURATION_NS);
        dpdfnet_filter_info.filter_audio(filter.get(), &input);
      }
      require(eventually([&] { return property_updates.load() > 0; }),
              "processing failure did not refresh properties");
      require(summary().find("processing error") != std::string::npos,
              "status did not show the transient failure");
      const auto before = property_updates.load();
      storage.left.fill(0);
      storage.right.fill(0);
      // A failure clears after ten seconds of clean audio.
      for (uint64_t packet = 2; packet < 1102; ++packet) {
        auto input = storage.direct_packet(1000000000ULL +
                                            packet * PACKET_DURATION_NS);
        dpdfnet_filter_info.filter_audio(filter.get(), &input);
      }
      require(eventually([&] { return property_updates.load() > before; }),
              "processing recovery did not refresh properties");
      require(summary().find("processing error") == std::string::npos,
              "status retained a recovered processing error");
    } else {
      obs_source_set_enabled(source, false);
      require(eventually([&] { return property_updates.load() > 0; }),
              "disabling the filter did not refresh properties");
      require(summary().rfind("Disabled\n", 0) == 0,
              "disabled filter still claimed to be active");
      const auto before = property_updates.load();
      obs_source_set_enabled(source, true);
      require(eventually([&] { return property_updates.load() > before; }),
              "enabling the filter did not refresh properties");
      require(summary().rfind("Active\n", 0) == 0,
              "enabled filter did not return to active");

      ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
      obs_data_set_string(settings, "model_path",
                          (fixtures / "missing.onnx").string().c_str());
      obs_data_set_bool(settings, "bypass", true);
      dpdfnet_filter_info.update(filter.get(), settings);
      obs_property_modified(obs_properties_get(properties, "bypass"), settings);
      const std::string text = obs_property_description(
          obs_properties_get(properties, "status_summary"));
      require(text.rfind("Bypass\n", 0) == 0 &&
                  text.find("selected model failed to load") != std::string::npos,
              "model-load error hid bypass or its own warning");
    }
  }
}

// Three failures disable processing. The status says so and what listeners
// hear, the properties window refreshes, audio keeps passing through, and
// Reset processing starts over.
void test_failure_circuit(const std::filesystem::path &fixtures,
                          const LogCapture &logs) {
  const size_t first_line = logs.size();
  ObsData settings;
  // Passes silence through and fails inference on anything else.
  configure_custom_model(
      settings, (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  ObsSource source(obs_source_create_private(
      TEST_SOURCE_ID, "failure circuit owner", settings));
  std::atomic<uint64_t> property_updates{0};
  signal_handler_t *signals = obs_source_get_signal_handler(source);
  signal_handler_connect(signals, "update_properties", count_property_update,
                         &property_updates);
  struct Disconnect {
    signal_handler_t *signals;
    std::atomic<uint64_t> *counter;
    ~Disconnect() {
      signal_handler_disconnect(signals, "update_properties",
                                count_property_update, counter);
    }
  } disconnect{signals, &property_updates};
  DirectFilter filter(settings, source);
  PacketStorage storage;
  uint64_t packet = 0;
  const auto feed = [&](const PacketStorage &expected) {
    auto input =
        storage.direct_packet(1000000000ULL + packet++ * PACKET_DURATION_NS);
    auto *output = dpdfnet_filter_info.filter_audio(filter.get(), &input);
    if (packet < 10) // One packet of delay after the 80 ms held back.
      return output == nullptr;
    return output &&
           output->timestamp == input.timestamp - PACKET_DURATION_NS &&
           output->frames == PACKET_FRAMES &&
           std::equal(expected.left.begin(), expected.left.end(),
                      reinterpret_cast<float *>(output->data[0])) &&
           std::equal(expected.right.begin(), expected.right.end(),
                      reinterpret_cast<float *>(output->data[1]));
  };

  const auto sound = storage;
  storage.left.fill(0);
  storage.right.fill(0);
  const auto silence = storage;
  for (int packets = 0; packets < 12; ++packets)
    require(feed(silence), "the output did not start on silence");

  // The first packet and every second one after it complete a hop, and each
  // hop fails.
  storage = sound;
  require(feed(silence), "the first failure changed the queued audio");
  for (int packets = 0; packets < 5; ++packets)
    require(feed(sound), "repeated failures skipped or changed the original audio");
  require(eventually([&] {
            return logs.contains("processing disabled after repeated failures",
                                 first_line);
          }),
          "three failures did not disable processing");
  require(eventually([&] { return property_updates.load() > 0; }),
          "disabled processing did not refresh properties");
  for (int packets = 0; packets < 4; ++packets)
    require(feed(sound), "disabled processing did not pass audio through");

  ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
  const auto summary = [&] {
    return std::string(obs_property_description(
        obs_properties_get(properties, "status_summary")));
  };
  require(summary().rfind("Off\n", 0) == 0 &&
              summary().find("passing through unprocessed") !=
                  std::string::npos,
          "status did not say that processing is off and audio passes");

  obs_property_t *reset = obs_properties_get(properties, "reset_state");
  require(reset && obs_property_button_clicked(reset, nullptr),
          "Reset processing failed");
  require(summary().rfind("Active\n", 0) == 0,
          "Reset did not close the failure circuit");
  storage = silence;
  require(feed(sound), "Reset silenced the last packet of original audio");
  for (int packets = 0; packets < 10; ++packets)
    require(feed(silence), "Reset did not resume processing the new input");
  ObsProperties after(dpdfnet_filter_info.get_properties(filter.get()));
  require(std::string(obs_property_description(
                          obs_properties_get(after, "status_summary")))
                  .rfind("Active\n", 0) == 0,
          "processing did not stay on after Reset");
}

void test_model_delay_readout(const std::filesystem::path &fixtures) {
  for (bool delayed : {false, true}) {
    ObsData settings;
    configure_custom_model(settings,
                           (fixtures / (delayed ? "valid_delayed_identity.onnx"
                                                : "valid_identity.onnx"))
                               .string());
    ObsSource source(obs_source_create_private(TEST_SOURCE_ID,
                                               "model delay owner", settings));
    DirectFilter filter(settings, source);
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    const std::string details =
        obs_property_description(obs_properties_get(properties, "status_info"));
    require(details.find(delayed ? "Model and STFT delay: 50 ms"
                                 : "Model and STFT delay: 10 ms") !=
                std::string::npos,
            "diagnostics did not include the model's declared delay and STFT");
  }
}

// OBS resyncs a source once its timestamps drift 70 ms from its sample count,
// and it can only see that drift if the filter passes capture timestamps
// through. A capture clock that runs fast stamps each packet a little less
// than one packet after the last.
void test_output_keeps_capture_timestamps(
    const std::filesystem::path &fixtures) {
  constexpr uint64_t FIRST_TIMESTAMP_NS = 1000000000ULL;
  constexpr uint64_t FAST_CLOCK_STEP_NS = PACKET_DURATION_NS - 100000;
  ObsData settings;
  configure_custom_model(settings,
                         (fixtures / "valid_delayed_identity.onnx").string());
  ObsSource source(obs_source_create_private(TEST_SOURCE_ID,
                                             "timestamp owner", settings));
  DirectFilter filter(settings, source);
  PacketStorage storage;
  // Each output carries one whole input packet, in order. The first 75 ms are
  // held back.
  uint64_t outputs = 8;
  for (uint64_t packet = 0; packet < 64; ++packet) {
    struct obs_audio_data input = storage.direct_packet(
        FIRST_TIMESTAMP_NS + packet * FAST_CLOCK_STEP_NS);
    const struct obs_audio_data *output =
        dpdfnet_filter_info.filter_audio(filter.get(), &input);
    if (!output)
      continue;
    require(output != &input && output->frames == PACKET_FRAMES,
            "fast capture clock test did not get whole processed packets");
    require(output->timestamp ==
                FIRST_TIMESTAMP_NS + outputs * FAST_CLOCK_STEP_NS,
            "filter moved an output away from its capture timestamp");
    ++outputs;
  }
  require(outputs > 32, "fast capture clock test saw too little audio");
}

// OBS appends audio less than 70 ms from where it expects it, although its
// mixer has moved on while the filter filled its delay, so the mic stays late.
// The first delayed output has to skip further than that to be placed by its
// timestamp.
void test_first_output_is_placed_by_timestamp(
    const std::filesystem::path &fixtures) {
  struct RestoreAudio {
    ~RestoreAudio() { reset_audio(SPEAKERS_STEREO); }
  } restore_audio;
  for (uint32_t rate : {SAMPLE_RATE, uint32_t{44100}}) {
    reset_audio(SPEAKERS_STEREO, rate);
    ObsData settings;
    configure_custom_model(settings, "");
    ObsSource source(
        obs_source_create_private(TEST_SOURCE_ID, "start owner", settings));
    DirectFilter filter(settings, source);
    PacketStorage storage;
    const uint64_t packet_ns = uint64_t{PACKET_FRAMES} * 1'000'000'000 / rate;
    uint64_t timestamp = 1'000'000'000;
    struct obs_audio_data input;
    const auto feed = [&] {
      input = storage.direct_packet(timestamp);
      timestamp += packet_ns;
      return dpdfnet_filter_info.filter_audio(filter.get(), &input);
    };
    const auto require_placed = [&](const std::string &when) {
      const uint64_t start = timestamp;
      struct obs_audio_data *output = nullptr;
      for (int packet = 0; packet < 32 && !output; ++packet)
        output = feed();
      require(output && output != &input &&
                  output->timestamp >= start + 70'000'000 &&
                  output->timestamp < start + 100'000'000,
              "OBS would append the first output " + when);
      for (int packet = 0; packet < 32; ++packet)
        require(feed() != nullptr, "the output stopped again " + when);
    };

    for (int packet = 0; packet < 8; ++packet)
      require(feed() == &input, "audio without a model was held back");
    obs_data_set_string(
        settings, "model_path",
        (fixtures / "valid_delayed_identity.onnx").string().c_str());
    dpdfnet_filter_info.update(filter.get(), settings);
    require_placed("after direct audio");

    obs_source_set_enabled(source, false);
    timestamp += 20 * packet_ns;
    obs_source_set_enabled(source, true);
    require_placed("after the filter was turned back on");

    obs_source_set_enabled(source, false);
    obs_source_set_enabled(source, true);
    // A capture clock that starts over must not hold the output back until it
    // catches up.
    for (int packet = 0; packet < 4; ++packet)
      require(feed() == nullptr, "the output started too early");
    timestamp = 500'000'000;
    struct obs_audio_data *output = nullptr;
    for (int packet = 0; packet < 32 && !output; ++packet)
      output = feed();
    require(output != nullptr, "a backward timestamp jump held the output");
  }
}

// Runs the filter's realtime overload handling end to end: the guard trips,
// processing pauses, the worker retries on schedule in probe mode, a probe
// that still overloads pauses again with the next delay, and a probe that
// keeps up recovers and restarts the schedule. Extra measured processing
// time stands in for a slow machine, and the retry deadlines are divided so
// the test does not wait the real 10 and 30 seconds. The logs keep the real
// delays.
void test_overload_retry_chain(const std::filesystem::path &fixtures,
                               const LogCapture &logs) {
  struct HookReset {
    ~HookReset() {
      dpdfnet_test_extra_processing_ns = 0;
      dpdfnet_test_retry_delay_divisor = 1;
    }
  } hook_reset;

  ObsData settings;
  configure_custom_model(settings,
                         (fixtures / "valid_identity.onnx").string());
  ObsSource source(obs_source_create_private(TEST_SOURCE_ID,
                                             "overload owner", settings));
  std::atomic<uint64_t> property_updates{0};
  signal_handler_t *signals = obs_source_get_signal_handler(source);
  signal_handler_connect(signals, "update_properties", count_property_update,
                         &property_updates);
  struct Disconnect {
    signal_handler_t *signals;
    std::atomic<uint64_t> *counter;
    ~Disconnect() {
      signal_handler_disconnect(signals, "update_properties",
                                count_property_update, counter);
    }
  } disconnect{signals, &property_updates};
  DirectFilter filter(settings, source);

  PacketStorage storage;
  uint64_t timestamp = 1000000000ULL;
  const auto feed = [&](size_t packets) {
    for (size_t packet = 0; packet < packets; ++packet) {
      struct obs_audio_data input = storage.direct_packet(timestamp);
      (void)dpdfnet_filter_info.filter_audio(filter.get(), &input);
      timestamp += PACKET_DURATION_NS;
    }
  };
  const auto summary = [&] {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    const char *text = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    return std::string(text ? text : "");
  };
  // Feeds overloaded audio until the filter logs a pause, and returns the
  // log index from before the trip. It watches the log, not the status:
  // building the properties records the status as shown, which would hide
  // the refresh this test checks. The retry deadline starts at the trip, so
  // the overload stops as soon as the pause is logged; a slow runner must
  // not still be overloaded when the retry runs. The worker thread writes
  // the log, so on a busy runner it can trail the pause past the last packet.
  const auto overload_until_paused = [&](const char *what) {
    const size_t from = logs.size();
    const auto paused = [&] {
      return logs.contains("sustained realtime overload", from);
    };
    dpdfnet_test_extra_processing_ns = 30000000;
    for (int packet = 0; packet < 400 && !paused(); ++packet)
      feed(1);
    dpdfnet_test_extra_processing_ns = 0;
    require(eventually(paused),
            std::string(what) + ": overload did not pause processing");
    return from;
  };

  feed(20);
  require(summary().rfind("Active\n", 0) == 0,
          "overload test did not start active");

  // First trip, on the relaxed thresholds. A 1 s deadline leaves time to
  // see the pause before the retry.
  dpdfnet_test_retry_delay_divisor = 10;
  const uint64_t updates_before = property_updates.load();
  size_t from = overload_until_paused("first overload");
  require(eventually([&] {
            return logs.contains("sustained realtime overload", from) &&
                   logs.contains("retrying in 10 s", from);
          }),
          "first overload was not logged with a 10 s retry");
  // Inside the 1 s retry, whose own refresh must not stand in.
  require(eventually([&] { return property_updates.load() > updates_before; },
                     50),
          "pause did not refresh an open properties window");
  require(summary().rfind("Paused\n", 0) == 0,
          "status did not show the pause");
  require(eventually([&] {
            return logs.contains(
                "retrying processing after realtime overload (attempt 1)",
                from);
          }),
          "the first retry did not run");
  require(summary().find("recovering after an overload") != std::string::npos,
          "status did not show the retry probe");

  // An overload during the probe pauses again with the next delay. Later
  // deadlines stay at 100 ms or more, so a slow sanitizer build still sees
  // each pause before its retry.
  dpdfnet_test_retry_delay_divisor = 100;
  from = overload_until_paused("probe overload");
  require(eventually([&] {
            return logs.contains("retrying in 30 s", from) &&
                   logs.contains(
                       "retrying processing after realtime overload "
                       "(attempt 2)",
                       from);
          }),
          "an overloaded probe did not pause and retry on the next delay");

  // A probe that keeps up for 10 s of audio recovers.
  from = logs.size();
  feed(1100);
  require(eventually([&] {
            return logs.contains(
                "processing recovered after realtime overload", from);
          }),
          "a probe that kept up did not recover");
  const std::string recovered = summary();
  require(recovered.rfind("Active\n", 0) == 0 &&
              recovered.find("recovering after an overload") ==
                  std::string::npos,
          "status did not return to active after recovery");

  // Recovery restarts the schedule at its first delay.
  from = overload_until_paused("overload after recovery");
  require(eventually([&] {
            return logs.contains("retrying in 10 s", from) &&
                   logs.contains(
                       "retrying processing after realtime overload "
                       "(attempt 1)",
                       from);
          }),
          "recovery did not restart the retry schedule");
  // The worker refreshes the window after it logs the retry. Wait for one more
  // pass, or the next pause could land first and leave nothing to refresh.
  const uint64_t passes = dpdfnet_test_worker_passes;
  obs_source_set_enabled(source, true);
  require(eventually([&] { return dpdfnet_test_worker_passes > passes; }),
          "the worker did not finish the retry");

  // Reset updates an open window itself. A pause after it must still rebuild
  // the window, although the worker's last rebuild was for a pause too.
  dpdfnet_test_retry_delay_divisor = 1;
  uint64_t before = property_updates.load();
  overload_until_paused("overload before reset");
  require(eventually([&] { return property_updates.load() > before; }),
          "pause before reset did not refresh the properties window");
  {
    ObsProperties properties(dpdfnet_filter_info.get_properties(filter.get()));
    obs_property_t *reset = obs_properties_get(properties, "reset_state");
    require(reset && obs_property_button_clicked(reset, nullptr),
            "Reset processing failed");
    const char *text = obs_property_description(
        obs_properties_get(properties, "status_summary"));
    require(text && std::string(text).rfind("Active\n", 0) == 0,
            "Reset did not resume processing");
  }
  before = property_updates.load();
  overload_until_paused("overload after reset");
  // Well inside the 10 s retry, whose own refresh must not stand in.
  require(eventually([&] { return property_updates.load() > before; }, 200),
          "a pause after Reset did not refresh the properties window");
}

void test_failed_resampled_channel_switch(
    const std::filesystem::path &fixtures) {
  constexpr uint32_t rate = 44100;
  reset_audio(SPEAKERS_STEREO, rate);
  struct RestoreAudio {
    ~RestoreAudio() { reset_audio(SPEAKERS_STEREO); }
  } restore_audio;
  ObsData settings;
  configure_custom_model(settings, (fixtures / "valid_identity.onnx").string());
  ObsSource source(
      obs_source_create_private(TEST_SOURCE_ID, "switch owner", settings));
  DirectFilter filter(settings, source);
  PacketStorage storage;
  storage.left.fill(0.4f);
  storage.right.fill(0.0f);
  uint64_t timestamp = 1'000'000'000;
  const auto peak = [&] {
    float maximum = 0.0f;
    size_t processed = 0;
    const auto allocations =
        filter_test_instrumentation::callback_allocations.load();
    const auto frees =
        filter_test_instrumentation::callback_deallocations.load();
    for (int n = 0; n < 24; ++n) {
      auto input = storage.direct_packet(timestamp);
      timestamp += uint64_t{PACKET_FRAMES} * 1'000'000'000 / rate;
      obs_audio_data *output;
      {
        CallbackScope scope;
        output = dpdfnet_filter_info.filter_audio(filter.get(), &input);
      }
      if (!output)
        continue;
      require(output != &input,
              "channel switch unexpectedly passed audio through");
      const auto *samples = reinterpret_cast<const float *>(output->data[0]);
      for (uint32_t i = 0; i < output->frames; ++i)
        maximum = std::max(maximum, std::abs(samples[i]));
      processed += output->frames;
    }
    require(filter_test_instrumentation::callback_allocations.load() ==
                    allocations &&
                filter_test_instrumentation::callback_deallocations.load() ==
                    frees,
            "resampled channel switch allocated or freed storage on the audio "
            "callback");
    require(processed >= 10 * PACKET_FRAMES, "too little resampled audio");
    return maximum;
  };
  require(peak() > 0.39f, "active channel did not reach the filter output");
  obs_data_set_int(settings, "input_channel", 1);
  obs_data_set_string(
      settings, "model_path",
      (fixtures / "valid_delayed_identity.onnx").string().c_str());
  dpdfnet_test_fail_next_resampler = true;
  dpdfnet_filter_info.update(filter.get(), settings);
  require(!dpdfnet_test_fail_next_resampler,
          "model switch did not try new resamplers");
  require(peak() == 0.0f,
          "failed model switch leaked audio from the old channel");
}

// Timestamp jumps on the resampled path rebuild the resamplers each time,
// but the status stays the same, so an open properties window must not be
// rebuilt under the user for each one.
void test_jumps_do_not_rebuild_properties(const std::filesystem::path &fixtures,
                                          const LogCapture &logs) {
  constexpr uint32_t rate = 44100;
  reset_audio(SPEAKERS_STEREO, rate);
  struct RestoreAudio {
    ~RestoreAudio() { reset_audio(SPEAKERS_STEREO); }
  } restore_audio;

  ObsData settings;
  configure_custom_model(settings,
                         (fixtures / "valid_identity.onnx").string());
  ObsSource source(
      obs_source_create_private(TEST_SOURCE_ID, "jump owner", settings));
  std::atomic<uint64_t> property_updates{0};
  signal_handler_t *signals = obs_source_get_signal_handler(source);
  signal_handler_connect(signals, "update_properties", count_property_update,
                         &property_updates);
  struct Disconnect {
    signal_handler_t *signals;
    std::atomic<uint64_t> *counter;
    ~Disconnect() {
      signal_handler_disconnect(signals, "update_properties",
                                count_property_update, counter);
    }
  } disconnect{signals, &property_updates};
  DirectFilter filter(settings, source);

  PacketStorage storage;
  const uint64_t packet_ns = static_cast<uint64_t>(
      static_cast<double>(PACKET_FRAMES) / rate * 1e9);
  uint64_t timestamp = 1000000000ULL;
  const auto feed = [&](size_t packets) {
    for (size_t packet = 0; packet < packets; ++packet) {
      struct obs_audio_data input = storage.direct_packet(timestamp);
      (void)dpdfnet_filter_info.filter_audio(filter.get(), &input);
      timestamp += packet_ns;
    }
  };

  feed(20);
  for (int jump = 0; jump < 3; ++jump) {
    const size_t from = logs.size();
    const uint64_t passes = dpdfnet_test_worker_passes;
    timestamp += 200000000ULL;
    feed(1);
    // The worker reads the status after it logs the rebuild. Wait for that
    // too, or it could read the status during the next jump.
    require(eventually([&] {
              return logs.contains("activated fresh", from) &&
                     dpdfnet_test_worker_passes > passes;
            }),
            "a resampled timestamp jump did not rebuild the resamplers");
    feed(20);
  }
  // The first event may refresh once: the worker has not seen a status yet.
  require(property_updates.load() <= 1,
          "timestamp jumps rebuilt the properties window although the "
          "status did not change");
}

struct CaptureState {
  std::atomic<uint64_t> callbacks{0};
};

void capture_audio(void *data, obs_source_t *, const struct audio_data *audio,
                   bool) {
  if (audio && audio->frames)
    static_cast<CaptureState *>(data)->callbacks.fetch_add(
        1, std::memory_order_relaxed);
}

void test_obs_lifecycle(const std::string &model_path) {
  ObsData filter_settings;
  configure_custom_model(filter_settings, model_path);
  ObsSource source(obs_source_create_private(
      TEST_SOURCE_ID, "filter lifecycle source", nullptr));
  ObsSource filter(obs_source_create_private(
      "obs_dpdfnet_filter", "DPDFNet lifecycle filter", filter_settings));

  BarrierState barrier;
  active_barrier = &barrier;
  ObsSource barrier_filter(obs_source_create_private(
      BARRIER_FILTER_ID, "post-DPDFNet barrier", nullptr));
  active_barrier = nullptr;

  // libobs traverses audio filters from the back of its array. Adding the
  // DPDFNet filter first makes the barrier run after it and hold libobs's
  // filter mutex while another thread updates, toggles, and removes DPDFNet.
  obs_source_filter_add(source, filter);
  obs_source_filter_add(source, barrier_filter);
  require(obs_source_filter_count(source) == 2,
          "failed to attach lifecycle filters");

  CaptureState capture;
  obs_source_add_audio_capture_callback(source, capture_audio, &capture);

  {
    std::lock_guard<std::mutex> lock(barrier.mutex);
    barrier.armed = true;
  }

  PacketStorage storage;
  std::thread producer([&] {
    const uint64_t start = os_gettime_ns();
    for (uint64_t packet = 0; packet < 64; ++packet) {
      const struct obs_source_audio audio =
          storage.source_packet(start + packet * PACKET_DURATION_NS);
      obs_source_output_audio(source, &audio);
      std::lock_guard<std::mutex> lock(barrier.mutex);
      if (barrier.entered)
        return;
    }
  });

  bool entered = false;
  {
    std::unique_lock<std::mutex> lock(barrier.mutex);
    entered = barrier.condition.wait_for(lock, std::chrono::seconds(20),
                                         [&] { return barrier.entered; });
  }
  if (!entered) {
    producer.join();
    throw TestFailure("post-DPDFNet barrier received no processed audio");
  }

  ObsData update;
  obs_data_set_int(update, "input_channel", 1);
  obs_data_set_double(update, "wet_mix", 50.0);
  obs_data_set_double(update, "output_gain_db", -1.0);
  obs_source_update(filter, update);
  obs_source_set_enabled(filter, false);
  obs_source_set_enabled(filter, true);

  std::mutex remove_mutex;
  std::condition_variable remove_condition;
  bool remove_started = false;
  std::atomic<bool> remove_returned{false};
  std::thread remover([&] {
    {
      std::lock_guard<std::mutex> lock(remove_mutex);
      remove_started = true;
    }
    remove_condition.notify_one();
    obs_source_filter_remove(source, filter);
    remove_returned = true;
  });

  {
    std::unique_lock<std::mutex> lock(remove_mutex);
    remove_condition.wait(lock, [&] { return remove_started; });
  }
  // Removal first takes libobs's filter mutex, which the barrier holds, and
  // nothing observable happens before that. A started call reaches it in
  // microseconds, so holding the barrier 50 ms makes the overlap all but
  // certain, and removal must not finish while the packet is still held.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const bool removed_while_held = remove_returned;
  {
    std::lock_guard<std::mutex> lock(barrier.mutex);
    barrier.release = true;
  }
  barrier.condition.notify_all();

  producer.join();
  remover.join();

  require(!removed_while_held,
          "filter removal finished while a downstream filter held its packet");
  require(barrier.audio_valid,
          "update or enable overlap invalidated audio still held by libobs");
  require(capture.callbacks.load(std::memory_order_relaxed) > 0,
          "libobs did not deliver filtered audio after the lifecycle overlap");
  require(obs_source_filter_count(source) == 1,
          "DPDFNet filter removal did not complete");

  obs_source_remove_audio_capture_callback(source, capture_audio, &capture);
  obs_source_filter_remove(source, barrier_filter);
  require(obs_source_filter_count(source) == 0,
          "barrier filter removal did not complete");
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 3 && argc != 4) {
    std::cerr << "usage: dpdfnet-filter-tests <model.onnx> "
                 "<fixture-directory> [plugin-library]\n";
    return 2;
  }

  // libobs sets the log handler and its parameter as two separate plain
  // writes, so a handler installed while libobs threads run can be called
  // with another handler's parameter. Install both before obs_startup starts
  // any thread, and keep them until after obs_shutdown.
  LogCapture logs;
  CallbackLogProbe log_probe;
  bool started = false;
  try {
#if DPDFNET_COUNT_ALLOCATIONS
    const auto before =
        filter_test_instrumentation::callback_allocations.load();
    const auto frees =
        filter_test_instrumentation::callback_deallocations.load();
    {
      CallbackScope callback;
      void *memory = ::operator new(64);
      ::operator delete(memory);
    }
    require(filter_test_instrumentation::callback_allocations.load() ==
                    before + 1 &&
                filter_test_instrumentation::callback_deallocations.load() ==
                    frees + 1,
            "callback allocation or deallocation instrumentation is inactive");
#else
    std::cout << "[SKIP] allocation counting under AddressSanitizer\n";
#endif
    const std::filesystem::path model =
        std::filesystem::absolute(argv[1]).lexically_normal();
    require(std::filesystem::is_regular_file(model),
            "model path does not name a regular file");

    require(obs_startup("en-US", nullptr, nullptr), "obs_startup failed");
    started = true;
    reset_audio(SPEAKERS_STEREO);

    const struct obs_source_info test_source_info = make_test_source_info();
    const struct obs_source_info barrier_filter_info =
        make_barrier_filter_info();
    obs_register_source(&test_source_info);
    obs_register_source(&barrier_filter_info);
    obs_register_source(&dpdfnet_filter_info);

    // Give the instrumented filter the same bundled-file lookup as the plugin.
    if (argc == 4) {
      obs_module_t *module = nullptr;
      require(obs_open_module(
                  &module, argv[3],
                  model.parent_path().parent_path().u8string().c_str()) ==
                  MODULE_SUCCESS,
              "could not open module for bundled model lookup");
      obs_module_set_pointer(module);
      test_backend_switch(model, logs);
    }
    test_prepared_cold_changes(argv[2]);
    test_empty_custom_model_error();
    test_direct_callbacks(model.string(), log_probe);
    test_obs_lifecycle(model.string());
    test_failed_inference_counts_toward_load(argv[2], logs);
    test_status_transitions(argv[2]);
    test_failure_circuit(argv[2], logs);
    test_model_delay_readout(argv[2]);
    test_output_keeps_capture_timestamps(argv[2]);
    test_first_output_is_placed_by_timestamp(argv[2]);
    test_overload_retry_chain(argv[2], logs);
    test_failed_resampled_channel_switch(argv[2]);
    test_jumps_do_not_rebuild_properties(argv[2], logs);

    obs_shutdown();
    std::cout << "[PASS] filter callback and OBS lifecycle integration\n";
    return 0;
  } catch (const std::exception &ex) {
    if (started)
      obs_shutdown();
    std::cerr << "[FAIL] " << ex.what() << '\n';
    return 1;
  }
}

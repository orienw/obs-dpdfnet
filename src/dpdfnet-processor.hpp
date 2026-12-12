// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "dpdfnet-model.hpp"
#include "ring.hpp"
#include "stft.hpp"

#include <media-io/audio-resampler.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

constexpr size_t DPDFNET_MAX_AUDIO_PLANES = 8;
constexpr uint32_t DPDFNET_MAX_REALTIME_PACKET_FRAMES = 8192;

struct DpdfnetPacketInfo {
  uint32_t frames = 0;
  uint64_t timestamp = 0;
};

struct DpdfnetBoundaryCapacity {
  std::array<size_t, DPDFNET_MAX_AUDIO_PLANES> samples{};
  size_t packets = 0;
};

struct DpdfnetBoundaryStorage {
  bool fits(const DpdfnetBoundaryCapacity &capacity) const;
  void prepare(const DpdfnetBoundaryCapacity &capacity);
  std::array<std::vector<float>, DPDFNET_MAX_AUDIO_PLANES> audio;
  std::vector<DpdfnetPacketInfo> packets;
};

struct DpdfnetRealtimeCapacity {
  size_t input_samples = 0;
  size_t output_samples = 0;
  size_t dry_samples = 0;
  size_t packet_infos = 0;
};

struct DpdfnetRealtimeStorage {
  Ring<float> input_mono;
  Ring<float> output_mono;
  Ring<DpdfnetPacketInfo> info_queue;
  std::array<Ring<float>, DPDFNET_MAX_AUDIO_PLANES> dry_buffers;
  std::vector<float> mono_scratch;
  std::vector<float> dry_scratch;
  std::vector<float> enhanced_scratch;
  std::vector<float> zero_scratch;
  std::vector<float> frame;
  std::vector<float> enhanced_hop;
  std::vector<float> noisy_history;
};

struct DpdfnetModelBundle {
  std::unique_ptr<DpdfnetInference> model;
  std::unique_ptr<StreamingStft> stft;
  DpdfnetRealtimeStorage realtime;
};

float dpdfnet_db_to_amp(double db);
DpdfnetRealtimeCapacity plan_dpdfnet_realtime_capacity(int model_sample_rate,
                                                       int n_fft,
                                                       int delay_samples = 0);
DpdfnetModelBundle
prepare_dpdfnet_model(const std::string &path,
                      DpdfnetBackend backend = DpdfnetBackend::Onnx);
void prefill_dpdfnet_model_bundle(DpdfnetModelBundle &bundle, size_t channels,
                                  size_t frames);

class DpdfnetResamplers {
public:
  DpdfnetResamplers() = default;
  ~DpdfnetResamplers();

  DpdfnetResamplers(const DpdfnetResamplers &) = delete;
  DpdfnetResamplers &operator=(const DpdfnetResamplers &) = delete;
  DpdfnetResamplers(DpdfnetResamplers &&other) noexcept;
  DpdfnetResamplers &operator=(DpdfnetResamplers &&other) noexcept;

  explicit operator bool() const { return input_ && output_; }
  uint32_t native_rate() const { return native_rate_; }
  int model_rate() const { return model_rate_; }
  uint64_t delay_ns() const { return delay_ns_; }
  size_t prefill_frames() const { return prefill_frames_; }

private:
  friend DpdfnetResamplers prepare_dpdfnet_resamplers(uint32_t, int, int);
  friend class DpdfnetProcessor;

  void clear();

  audio_resampler_t *input_ = nullptr;
  audio_resampler_t *output_ = nullptr;
  uint32_t native_rate_ = 0;
  int model_rate_ = 0;
  uint64_t delay_ns_ = 0;
  size_t prefill_frames_ = 0;
};

DpdfnetResamplers prepare_dpdfnet_resamplers(uint32_t native_rate,
                                             int model_rate, int model_hop);

struct DpdfnetControls {
  int input_channel = 0;
  double attenuation_limit_db = 24.0;
  double wet_mix = 1.0;
  float output_gain = 1.0f;
  bool bypass = false;
};

struct DpdfnetAudioPacket {
  // Non-finite samples are silenced in place. Oversized packets also use
  // OBS's planes to return the delayed original audio.
  std::array<float *, DPDFNET_MAX_AUDIO_PLANES> data = {};
  uint32_t frames = 0;
  uint64_t timestamp = 0;
};

enum class DpdfnetDisposition {
  Passthrough, // Return the original packet.
  Pending,
  Processed,
  DelayedPassthrough // Return original samples at their queued timestamps.
};
enum class DpdfnetEvent {
  None,
  RateMismatch,
  ResamplerRefreshNeeded,
  ProcessingFailure,
  CircuitOpened,
  OversizedPacket,
  CapacityInvariantFailure,
  RealtimeOverloadCircuitOpened,
  RealtimeOverloadRecovered,
  TimestampDiscontinuity,
  Count
};

enum class DpdfnetDisableReason {
  None,
  RepeatedProcessingFailures,
  RealtimeOverload
};

struct DpdfnetProcessResult {
  bool passed_through() const {
    return disposition == DpdfnetDisposition::Passthrough ||
           disposition == DpdfnetDisposition::DelayedPassthrough;
  }

  DpdfnetDisposition disposition = DpdfnetDisposition::Passthrough;
  DpdfnetEvent event = DpdfnetEvent::None;
  std::array<float *, DPDFNET_MAX_AUDIO_PLANES> data = {};
  uint32_t frames = 0;
  uint64_t timestamp = 0;
  size_t processed_hops = 0;
  size_t inference_hops = 0;
  size_t previous_model_hops = 0;
  // Only set when this callback ran both models.
  uint64_t model_handoff_ns = 0;
  bool resampler_refresh_needed = false;
  std::array<char, 256> message = {};
};

struct DpdfnetProcessorSnapshot {
  bool has_model = false;
  bool resampling = false;
  bool bypass = false;
  bool processing_disabled = false;
  DpdfnetDisableReason disable_reason = DpdfnetDisableReason::None;
  bool resampler_refresh_required = false;
  bool capacity_recovery_pending = false;
  uint32_t sample_rate = 0;
  size_t channels = 0;
  int model_rate = 0;
  int n_fft = 0;
  int hop_size = 0;
  unsigned consecutive_failures = 0;
  uint64_t oversized_packets = 0;
  uint64_t capacity_failures = 0;
  uint64_t timestamp_discontinuities = 0;
  std::string model_path;
  std::string model_name;
  std::string last_error;
};

struct DpdfnetProcessorState {
  bool matches_geometry(const DpdfnetInference &model) const;
  bool has_model = false;
  bool resampling = false;
  bool bypass = false;
  bool processing_disabled = false;
  DpdfnetDisableReason disable_reason = DpdfnetDisableReason::None;
  bool resampler_refresh_required = false;
  bool capacity_recovery_pending = false;
  uint32_t sample_rate = 0;
  size_t channels = 0;
  int model_rate = 0;
  int n_fft = 0;
  int hop_size = 0;
  int output_delay_hops = 0;
  unsigned consecutive_failures = 0;
  uint64_t oversized_packets = 0;
  uint64_t capacity_failures = 0;
  uint64_t timestamp_discontinuities = 0;
  std::array<char, 256> last_error = {};
};

// Copies a processor state and the identity of its model. The caller keeps
// the model alive for the duration of the call.
DpdfnetProcessorSnapshot
make_dpdfnet_snapshot(const DpdfnetProcessorState &state,
                      const DpdfnetInference *model);

class DpdfnetProcessor {
public:
  DpdfnetProcessor();

  // A caller sharing the processor with the audio thread prepares any missing
  // boundary storage before the change and releases displaced storage
  // afterward.
  DpdfnetBoundaryCapacity boundary_growth() const;
  DpdfnetModelBundle replace_model(DpdfnetModelBundle model,
                                   DpdfnetBoundaryStorage *spare = nullptr);
  // Settings load models, and settings or the worker reclaim them.
  // The callback only stops using the previous model at the end of its fade.
  const DpdfnetInference *processing_model() const {
    return switch_fading_ ? previous_model_.get() : model_.get();
  }
  bool has_retired_model() const { return previous_model_ && !switch_fading_; }
  std::unique_ptr<DpdfnetInference> take_retired_model();
  DpdfnetResamplers replace_resamplers(DpdfnetResamplers resamplers,
                                       bool reset_model = true);
  DpdfnetResamplers release_invalid_resamplers();
  void set_format(uint32_t sample_rate, size_t channels);
  bool set_controls(const DpdfnetControls &controls,
                    DpdfnetBoundaryStorage *spare = nullptr);
  void reset_state(DpdfnetBoundaryStorage *spare = nullptr);
  void reset_stream();
  bool disable_for_realtime_overload(const char *message);
  bool resume_after_overload();

  DpdfnetProcessResult process(const DpdfnetAudioPacket &audio);
  DpdfnetProcessorState state() const;
  DpdfnetProcessorSnapshot snapshot() const;

  const DpdfnetInference *model() const { return model_.get(); }
  bool resampler_matches(uint32_t native_rate, int model_rate) const;

private:
  static constexpr uint32_t MAX_AUDIO_PACKET_FRAMES =
      DPDFNET_MAX_REALTIME_PACKET_FRAMES;
  static constexpr unsigned MAX_CONSECUTIVE_FAILURES = 3;
  // How far back the model's output is compared with its input. It covers the
  // longest output delay a model may declare, with room for its filter taps.
  static constexpr size_t GAIN_WINDOW_HOPS = 32;
  static constexpr uint64_t NS_PER_SECOND = 1000000000ULL;
  // OBS smooths audio timestamps that deviate by less than this
  // (TS_SMOOTHING_THRESHOLD), but only after filters have run, so the filter
  // treats the same deviations as continuous audio.
  static constexpr uint64_t MAX_TIMESTAMP_DEVIATION_NS = 70000000ULL;

  void reset_audio_state(bool keep_boundary = false);
  void reset_processing();
  void save_pending_audio(DpdfnetBoundaryStorage *spare);
  void clear_boundary_audio();
  bool emit_boundary_audio(DpdfnetProcessResult &result, uint32_t limit);
  void start_model_bridge();
  void recompute_mix();
  void recompute_path();
  void recompute_latency();
  bool timestamp_jump(uint64_t timestamp) const;
  bool buffers_can_accept(uint32_t frames) const;
  bool dry_buffers_have_frames(uint32_t frames) const;
  size_t to_model_frames(size_t native_frames) const;
  size_t to_native_frames(size_t model_frames) const;
  DpdfnetProcessResult process_packet(const DpdfnetAudioPacket &audio);
  bool push_input(const DpdfnetAudioPacket &audio);
  bool push_dry(const DpdfnetAudioPacket &audio);
  void pass_through(const DpdfnetAudioPacket &audio,
                    DpdfnetProcessResult &result);
  void process_available_hops(DpdfnetProcessResult &result);
  void count_clean_hop();
  void pop_output_packet(DpdfnetProcessResult &result, uint32_t input_frames);
  DpdfnetProcessResult failure_result(const char *message);
  DpdfnetProcessResult capacity_failure_result(uint32_t frames, bool oversized);

  std::unique_ptr<DpdfnetInference> model_;
  std::unique_ptr<DpdfnetInference> previous_model_;
  bool switch_fading_ = false;
  std::unique_ptr<StreamingStft> stft_;
  DpdfnetResamplers resamplers_;

  DpdfnetRealtimeStorage realtime_;
  std::array<std::vector<float>, DPDFNET_MAX_AUDIO_PLANES> output_storage_;

  // Captured audio a settings change would otherwise discard. Only settings
  // calls grow these rings. Each callback can return at most one OBS packet.
  std::array<Ring<float>, DPDFNET_MAX_AUDIO_PLANES> boundary_audio_;
  Ring<DpdfnetPacketInfo> boundary_packets_;
  uint32_t boundary_packet_offset_ = 0;
  uint64_t boundary_next_timestamp_ = 0;
  bool boundary_awaiting_input_ = false;
  size_t discard_resampler_prefill_ = 0;

  uint32_t sample_rate_ = 0;
  size_t channels_ = 0;
  size_t lfe_channel_ = DPDFNET_MAX_AUDIO_PLANES;
  uint64_t expected_timestamp_ = 0;
  bool have_timestamp_ = false;
  uint64_t output_latency_ns_ = 0;
  uint32_t output_packet_offset_ = 0;
  // Original samples ahead of the restarted model's first output.
  size_t dry_prefix_ = 0;
  size_t noisy_history_offset_ = 0;
  int warmup_hops_ = 0;
  int bridge_hops_ = 0;
  int fade_in_hops_ = 1;
  int fade_out_hops_ = 1;
  // Suppression depth in steps of 1 / (fade_in_hops_ * fade_out_hops_).
  int depth_steps_ = 1;
  // Whether any processed audio has gone out since the lanes were last reset.
  bool emitted_since_reset_ = false;
  bool resample_path_ = false;
  bool resamplers_valid_ = true;
  bool rate_warning_reported_ = false;
  bool process_error_reported_ = false;
  DpdfnetDisableReason disable_reason_ = DpdfnetDisableReason::None;
  bool capacity_recovery_pending_ = false;
  unsigned consecutive_failures_ = 0;
  // Hops the model ran cleanly since the last failure, and how many clear it.
  // An overload pause leaves both, and the failure count, as they are.
  size_t healthy_hops_ = 0;
  size_t recovery_hops_ = 1;
  // The squared norm of the input spectrum of each recent hop.
  std::array<double, GAIN_WINDOW_HOPS> input_energies_ = {};
  size_t input_energy_index_ = 0;
  uint64_t oversized_packets_ = 0;
  uint64_t capacity_failures_ = 0;
  uint64_t timestamp_discontinuities_ = 0;
  // The first timestamp jump since a reset, waiting for a result with no
  // other event to report it on.
  bool discontinuity_pending_ = false;
  std::array<char, 256> discontinuity_message_ = {};
  std::array<char, 256> last_error_ = {};
  // Reported in place of last_error_ while an overload pause lasts.
  std::array<char, 256> overload_error_ = {};

  DpdfnetControls controls_;
  float attenuation_alpha_ = 0.0630957f;
  float dry_gain_ = 0.0f;
  float wet_gain_ = 1.0f;
  // Current gain = target + remaining frames * step back from the target.
  float dry_step_ = 0.0f;
  float wet_step_ = 0.0f;
  uint32_t mix_ramp_remaining_ = 0;
};

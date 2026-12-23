// SPDX-License-Identifier: GPL-2.0-or-later

#include "dpdfnet-processor.hpp"

#include <util/platform.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <pmmintrin.h>
#include <xmmintrin.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

#ifdef DPDFNET_FILTER_TEST_HOOKS
#include <atomic>
std::atomic<bool> dpdfnet_test_fail_next_resampler{false};
#endif

namespace {
constexpr uint32_t MIN_SUPPORTED_SAMPLE_RATE = 8000;
constexpr uint32_t MAX_SUPPORTED_SAMPLE_RATE = 384000;
constexpr size_t MAX_SUPPORTED_NFFT = 8192;
constexpr size_t MAX_RESAMPLER_PREFILL_FRAMES = 8192;
constexpr size_t RESAMPLE_BOUND_SLACK = 256;
// Around an overload pause, suppression fades out over the first time and
// back in over the second, so the noise floor never jumps by the full limit in
// one hop. The fade-out runs the model while the CPU is overloaded, so it is
// the shorter one.
constexpr double PAUSE_FADE_OUT_SECONDS = 0.1;
constexpr double RESUME_FADE_IN_SECONDS = 0.2;
// A failure stays on the count until the model has run cleanly for this long,
// so a fault that takes several hops to develop still opens the circuit.
constexpr double FAILURE_RECOVERY_SECONDS = 10.0;
// A working model does not amplify: measured by the norm of the spectrum, the
// bundled ones stay under 0.97 times their loudest recent input on speech and
// on stress signals. Output this far above the input, and louder than -20
// dBFS, is a broken model or runtime. The norm of a spectrum is about half the
// FFT size times the RMS level of its frame.
constexpr double MAX_MODEL_GAIN = 8.0;
constexpr double LOUD_NORM_PER_FFT_SAMPLE = 0.05;

#if defined(_M_X64) || defined(__x86_64__)
constexpr unsigned int MXCSR_FLUSH_ZERO = 0x8000;
constexpr unsigned int MXCSR_DENORMALS_ZERO = 0x0040;

struct DenormalModeGuard {
  DenormalModeGuard() : mxcsr_(_mm_getcsr()) {
    _mm_setcsr(mxcsr_ | MXCSR_FLUSH_ZERO | MXCSR_DENORMALS_ZERO);
  }
  ~DenormalModeGuard() { _mm_setcsr(mxcsr_); }

private:
  unsigned int mxcsr_;
};
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
// FZ flushes denormal inputs and results to zero on AArch64. The memory
// clobbers keep the audio buffers' loads and stores, and calls into the
// model, between the two writes.
constexpr uint64_t FPCR_FLUSH_ZERO = uint64_t{1} << 24;

struct DenormalModeGuard {
  DenormalModeGuard() {
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr_) : : "memory");
    __asm__ __volatile__("msr fpcr, %0"
                         :
                         : "r"(fpcr_ | FPCR_FLUSH_ZERO)
                         : "memory");
  }
  ~DenormalModeGuard() {
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr_) : "memory");
  }

private:
  uint64_t fpcr_;
};
#else
struct DenormalModeGuard {};
#endif

size_t scale_frames_ceil(size_t frames, uint32_t numerator,
                         uint32_t denominator) {
  return (frames * static_cast<size_t>(numerator) + denominator - 1) /
         denominator;
}

void include_capacity_for_rate(DpdfnetRealtimeCapacity &capacity,
                               uint32_t native_rate, uint32_t model_rate,
                               size_t n_fft, size_t delay_samples) {
  const bool resampling = native_rate != model_rate;
  const size_t input_gain =
      resampling ? scale_frames_ceil(DPDFNET_MAX_REALTIME_PACKET_FRAMES,
                                     model_rate, native_rate) +
                       RESAMPLE_BOUND_SLACK
                 : DPDFNET_MAX_REALTIME_PACKET_FRAMES;
  const size_t input_samples = n_fft + input_gain;
  const size_t synthesized_samples =
      resampling ? scale_frames_ceil(input_samples, native_rate, model_rate) +
                       RESAMPLE_BOUND_SLACK
                 : input_samples;
  const size_t output_samples =
      DPDFNET_MAX_REALTIME_PACKET_FRAMES + synthesized_samples;
  const size_t dry_samples = MAX_RESAMPLER_PREFILL_FRAMES +
                             DPDFNET_MAX_REALTIME_PACKET_FRAMES +
                             output_samples +
                             scale_frames_ceil(delay_samples, native_rate,
                                                model_rate);

  capacity.input_samples = std::max(capacity.input_samples, input_samples);
  capacity.output_samples = std::max(capacity.output_samples, output_samples);
  capacity.dry_samples = std::max(capacity.dry_samples, dry_samples);
  capacity.packet_infos = std::max(capacity.packet_infos, dry_samples);
}

audio_resampler_t *create_mono_resampler(uint32_t src_rate, uint32_t dst_rate) {
  struct resample_info src = {};
  src.samples_per_sec = src_rate;
  src.format = AUDIO_FORMAT_FLOAT;
  src.speakers = SPEAKERS_MONO;

  struct resample_info dst = src;
  dst.samples_per_sec = dst_rate;
  return audio_resampler_create(&dst, &src);
}

struct ResampleProbe {
  size_t delay_frames = 0;
  uint64_t delay_ns = 0;
  bool ok = false;
};

ResampleProbe probe_resampler_pair(audio_resampler_t *in,
                                   audio_resampler_t *out, uint32_t native_rate,
                                   uint32_t model_rate, int model_hop) {
  constexpr size_t MIN_PRIME_FRAMES = 16384;
  constexpr size_t FLUSH_FRAMES = 4096;
  constexpr size_t MAX_PLAUSIBLE_DELAY = 4096;
  constexpr uint64_t NS_PER_SECOND = 1000000000ULL;

  const size_t hop = model_hop > 0 ? static_cast<size_t>(model_hop) : 0;
  const size_t hop_native =
      (2 * hop * native_rate + model_rate - 1) / model_rate;
  const size_t prime_frames = std::max(MIN_PRIME_FRAMES, hop_native);

  std::vector<float> block(prime_frames, 0.0f);
  std::vector<float> collected;
  collected.reserve(prime_frames + 2 * FLUSH_FRAMES);

  const auto feed = [&](const float *data, uint32_t frames) {
    uint8_t *mid[DPDFNET_MAX_AUDIO_PLANES] = {};
    uint32_t mid_frames = 0;
    uint64_t ts_offset = 0;
    const uint8_t *input[DPDFNET_MAX_AUDIO_PLANES] = {
        reinterpret_cast<const uint8_t *>(data)};
    if (!audio_resampler_resample(in, mid, &mid_frames, &ts_offset, input,
                                  frames))
      return false;
    if (!mid_frames)
      return true;

    uint8_t *fin[DPDFNET_MAX_AUDIO_PLANES] = {};
    uint32_t fin_frames = 0;
    const uint8_t *mid_input[DPDFNET_MAX_AUDIO_PLANES] = {mid[0]};
    if (!audio_resampler_resample(out, fin, &fin_frames, &ts_offset, mid_input,
                                  mid_frames))
      return false;

    const float *samples = reinterpret_cast<const float *>(fin[0]);
    collected.insert(collected.end(), samples, samples + fin_frames);
    return true;
  };

  block[0] = 1.0f;
  if (!feed(block.data(), static_cast<uint32_t>(prime_frames)))
    return {};
  block[0] = 0.0f;
  if (!feed(block.data(), FLUSH_FRAMES))
    return {};

  const size_t fed = prime_frames + FLUSH_FRAMES;
  if (collected.size() > fed)
    return {};
  const size_t holdback = fed - collected.size();

  size_t peak = 0;
  float magnitude = 0.0f;
  for (size_t i = 0; i < collected.size(); ++i) {
    const float value = std::fabs(collected[i]);
    if (value > magnitude) {
      magnitude = value;
      peak = i;
    }
  }

  const float passband = std::min(1.0f, static_cast<float>(model_rate) /
                                            static_cast<float>(native_rate));
  if (magnitude < 0.5f * passband || peak > MAX_PLAUSIBLE_DELAY ||
      holdback > MAX_PLAUSIBLE_DELAY)
    return {};

  float tail = 0.0f;
  for (size_t i = peak + 512; i < collected.size(); ++i)
    tail = std::max(tail, std::fabs(collected[i]));
  if (tail > 1e-3f)
    return {};

  ResampleProbe probe;
  probe.delay_frames = holdback + peak;
  probe.delay_ns =
      static_cast<uint64_t>(static_cast<double>(probe.delay_frames) /
                                static_cast<double>(native_rate) *
                                static_cast<double>(NS_PER_SECOND) +
                            0.5);
  probe.ok = true;
  return probe;
}

// OBS speaker layouts are identified by their channel count. The layouts with
// an LFE channel carry it third (2.1) or fourth (4.1, 5.1, 7.1).
size_t lfe_channel_for(size_t channels) {
  switch (channels) {
  case 3:
    return 2;
  case 5:
  case 6:
  case 8:
    return 3;
  default:
    return DPDFNET_MAX_AUDIO_PLANES;
  }
}

// The squared norm of an interleaved spectrum. A double holds the square of
// any finite float, so a runaway value cannot overflow the sum.
double spectrum_energy(const float *spec, size_t size) {
  double energy = 0.0;
  for (size_t i = 0; i < size; ++i)
    energy += static_cast<double>(spec[i]) * spec[i];
  return energy;
}

// The largest output spectrum energy a working model produces after inputs
// whose loudest energy was loudest_input.
double max_output_energy(double loudest_input, size_t n_fft) {
  const double loud_norm =
      LOUD_NORM_PER_FFT_SAMPLE * static_cast<double>(n_fft);
  return std::max(MAX_MODEL_GAIN * MAX_MODEL_GAIN * loudest_input,
                  loud_norm * loud_norm);
}

// Small timestamp deviations belong to one stream. Drain across those
// packet boundaries, keeping the timestamp of the first sample returned.
DpdfnetPacketInfo take_packet_info(Ring<DpdfnetPacketInfo> &queue,
                                   uint32_t &offset, uint32_t available,
                                   uint32_t rate) {
  DpdfnetPacketInfo info;
  info.timestamp = queue.front().timestamp + offset * 1'000'000'000ULL / rate;
  while (info.frames < available && !queue.empty()) {
    const auto &packet = queue.front();
    const uint32_t frames =
        std::min(available - info.frames, packet.frames - offset);
    info.frames += frames;
    offset += frames;
    if (offset == packet.frames) {
      queue.pop(1);
      offset = 0;
    }
  }
  return info;
}
} // namespace

float dpdfnet_db_to_amp(double db) {
  return static_cast<float>(std::pow(10.0, db / 20.0));
}

DpdfnetRealtimeCapacity plan_dpdfnet_realtime_capacity(int model_sample_rate,
                                                       int n_fft,
                                                       int delay_samples) {
  DpdfnetRealtimeCapacity capacity{16384, 16384, 16384, 256};
  if (model_sample_rate < static_cast<int>(MIN_SUPPORTED_SAMPLE_RATE) ||
      model_sample_rate > static_cast<int>(MAX_SUPPORTED_SAMPLE_RATE) ||
      n_fft <= 0 || n_fft > static_cast<int>(MAX_SUPPORTED_NFFT) ||
      delay_samples < 0)
    return capacity;

  const auto model_rate = static_cast<uint32_t>(model_sample_rate);
  include_capacity_for_rate(capacity, MIN_SUPPORTED_SAMPLE_RATE, model_rate,
                            static_cast<size_t>(n_fft), delay_samples);
  include_capacity_for_rate(capacity, model_rate, model_rate,
                            static_cast<size_t>(n_fft), delay_samples);
  include_capacity_for_rate(capacity, MAX_SUPPORTED_SAMPLE_RATE, model_rate,
                            static_cast<size_t>(n_fft), delay_samples);
  return capacity;
}

DpdfnetModelBundle prepare_dpdfnet_model(const std::string &path,
                                         DpdfnetBackend backend) {
  DpdfnetModelBundle bundle;
  bundle.model = create_dpdfnet_model(std::filesystem::u8path(path), backend);
  std::fill_n(bundle.model->input_spectrum(), bundle.model->spectrum_size(),
              0.0f);
  bundle.model->enhance();
  // The same check live audio gets, so a model that is loud on silence is
  // refused before it replaces the active one.
  if (spectrum_energy(bundle.model->output_spectrum(),
                      bundle.model->spectrum_size()) >
      max_output_energy(0.0, static_cast<size_t>(bundle.model->n_fft())))
    throw std::runtime_error("DPDFNet model output far exceeded its input");
  bundle.model->reset();
  bundle.stft = std::make_unique<StreamingStft>(bundle.model->n_fft(),
                                                bundle.model->hop_size());

  const DpdfnetRealtimeCapacity capacity = plan_dpdfnet_realtime_capacity(
      bundle.model->sample_rate(), bundle.model->n_fft(),
      bundle.model->output_delay_hops() * bundle.model->hop_size());
  bundle.realtime.input_mono.reserve(capacity.input_samples);
  bundle.realtime.output_mono.reserve(capacity.output_samples);
  bundle.realtime.info_queue.reserve(capacity.packet_infos);
  for (auto &buffer : bundle.realtime.dry_buffers)
    buffer.reserve(capacity.dry_samples);
  bundle.realtime.mono_scratch.reserve(DPDFNET_MAX_REALTIME_PACKET_FRAMES);
  bundle.realtime.dry_scratch.reserve(DPDFNET_MAX_REALTIME_PACKET_FRAMES);
  bundle.realtime.enhanced_scratch.reserve(DPDFNET_MAX_REALTIME_PACKET_FRAMES);
  bundle.realtime.zero_scratch.assign(
      std::max<size_t>(DPDFNET_MAX_REALTIME_PACKET_FRAMES,
                       MAX_RESAMPLER_PREFILL_FRAMES),
      0.0f);
  bundle.realtime.frame.assign(static_cast<size_t>(bundle.model->n_fft()),
                               0.0f);
  bundle.realtime.enhanced_hop.assign(
      static_cast<size_t>(bundle.model->hop_size()), 0.0f);
  bundle.realtime.noisy_history.resize(bundle.model->output_delay_hops() *
                                       bundle.model->spectrum_size());
  return bundle;
}

void prefill_dpdfnet_model_bundle(DpdfnetModelBundle &bundle, size_t channels,
                                  size_t frames) {
  if (!frames)
    return;
  channels = std::clamp<size_t>(channels, 1, DPDFNET_MAX_AUDIO_PLANES);
  if (frames > bundle.realtime.zero_scratch.size())
    bundle.realtime.zero_scratch.resize(frames, 0.0f);
  for (size_t channel = 0; channel < channels; ++channel) {
    bundle.realtime.dry_buffers[channel].reserve(
        bundle.realtime.dry_buffers[channel].capacity() + frames);
    if (!bundle.realtime.dry_buffers[channel].try_push(
            bundle.realtime.zero_scratch.data(), frames))
      throw std::runtime_error("resampler prefill exceeds dry buffer capacity");
  }
}

DpdfnetResamplers::~DpdfnetResamplers() { clear(); }

DpdfnetResamplers::DpdfnetResamplers(DpdfnetResamplers &&other) noexcept {
  *this = std::move(other);
}

DpdfnetResamplers &
DpdfnetResamplers::operator=(DpdfnetResamplers &&other) noexcept {
  if (this == &other)
    return *this;
  clear();
  input_ = std::exchange(other.input_, nullptr);
  output_ = std::exchange(other.output_, nullptr);
  native_rate_ = std::exchange(other.native_rate_, 0);
  model_rate_ = std::exchange(other.model_rate_, 0);
  delay_ns_ = std::exchange(other.delay_ns_, 0);
  prefill_frames_ = std::exchange(other.prefill_frames_, 0);
  return *this;
}

void DpdfnetResamplers::clear() {
  audio_resampler_destroy(input_);
  audio_resampler_destroy(output_);
  input_ = nullptr;
  output_ = nullptr;
  native_rate_ = 0;
  model_rate_ = 0;
  delay_ns_ = 0;
  prefill_frames_ = 0;
}

DpdfnetResamplers prepare_dpdfnet_resamplers(uint32_t native_rate,
                                             int model_rate, int model_hop) {
  DpdfnetResamplers result;
  if (!native_rate || model_rate <= 0 ||
      native_rate == static_cast<uint32_t>(model_rate))
    return result;

#ifdef DPDFNET_FILTER_TEST_HOOKS
  if (dpdfnet_test_fail_next_resampler.exchange(false))
    throw std::runtime_error("failed to create audio resamplers");
#endif
  result.input_ =
      create_mono_resampler(native_rate, static_cast<uint32_t>(model_rate));
  result.output_ =
      create_mono_resampler(static_cast<uint32_t>(model_rate), native_rate);
  if (!result.input_ || !result.output_)
    throw std::runtime_error("failed to create audio resamplers");

  const ResampleProbe probe =
      probe_resampler_pair(result.input_, result.output_, native_rate,
                           static_cast<uint32_t>(model_rate), model_hop);
  if (!probe.ok)
    throw std::runtime_error("audio resampler alignment probe failed");

  result.native_rate_ = native_rate;
  result.model_rate_ = model_rate;
  result.delay_ns_ = probe.delay_ns;
  result.prefill_frames_ = probe.delay_frames;
  return result;
}

DpdfnetProcessor::DpdfnetProcessor() {
  for (auto &storage : output_storage_)
    storage.reserve(MAX_AUDIO_PACKET_FRAMES);
}

DpdfnetModelBundle
DpdfnetProcessor::replace_model(DpdfnetModelBundle bundle,
                                DpdfnetBoundaryStorage *spare) {
  const bool same_geometry =
      bundle.model && state().matches_geometry(*bundle.model);
  disable_reason_ = DpdfnetDisableReason::None;
  capacity_recovery_pending_ = false;
  consecutive_failures_ = 0;
  oversized_packets_ = 0;
  capacity_failures_ = 0;
  timestamp_discontinuities_ = 0;
  discontinuity_pending_ = false;
  process_error_reported_ = false;
  last_error_.fill(0);
  if (same_geometry) {
    if (have_timestamp_ && depth_steps_ > 0 && !switch_fading_) {
      previous_model_.swap(model_);
      switch_fading_ = true;
    }
    model_.swap(bundle.model);
    // Reselecting the engine still fading out turns the fade around with
    // its live recurrent state. Otherwise the newest request takes the slot.
    if (switch_fading_ && previous_model_->backend() == model_->backend() &&
        previous_model_->path() == model_->path()) {
      model_.swap(previous_model_);
      switch_fading_ = false;
    } else if (have_timestamp_ && !depth_steps_) {
      start_model_bridge();
    }
    return bundle;
  }
  if (bundle.model)
    save_pending_audio(spare);
  else
    clear_boundary_audio();
  model_.swap(bundle.model);
  stft_.swap(bundle.stft);
  std::swap(realtime_, bundle.realtime);
  switch_fading_ = false;
  discard_resampler_prefill_ = 0;
  recompute_path();
  recompute_latency();
  expected_timestamp_ = 0;
  have_timestamp_ = false;
  output_packet_offset_ = 0;
  dry_prefix_ = 0;
  noisy_history_offset_ = 0;
  warmup_hops_ = model_ ? model_->output_delay_hops() : 0;
  bridge_hops_ = 0;
  input_energies_.fill(0.0);
  const auto hops_in = [this](double seconds) {
    return model_ ? std::max(1, static_cast<int>(std::lround(
                                    seconds * model_->sample_rate() /
                                    model_->hop_size())))
                  : 1;
  };
  fade_in_hops_ = hops_in(RESUME_FADE_IN_SECONDS);
  fade_out_hops_ = hops_in(PAUSE_FADE_OUT_SECONDS);
  recovery_hops_ = static_cast<size_t>(hops_in(FAILURE_RECOVERY_SECONDS));
  depth_steps_ = fade_in_hops_ * fade_out_hops_;
  emitted_since_reset_ = false;
  mix_ramp_remaining_ = 0;
  return bundle;
}

std::unique_ptr<DpdfnetInference> DpdfnetProcessor::take_retired_model() {
  return switch_fading_ ? nullptr : std::move(previous_model_);
}

bool DpdfnetProcessorState::matches_geometry(
    const DpdfnetInference &model) const {
  return has_model && model_rate == model.sample_rate() &&
         n_fft == model.n_fft() && hop_size == model.hop_size() &&
         output_delay_hops == model.output_delay_hops();
}

DpdfnetResamplers
DpdfnetProcessor::replace_resamplers(DpdfnetResamplers resamplers,
                                     bool reset_model) {
  if (!resamplers_ && !resamplers) {
    resamplers_valid_ = true;
    return {};
  }
  const bool recovering =
      have_timestamp_ && !resample_path_ &&
      sample_rate_ != static_cast<uint32_t>(model_->sample_rate());
  DpdfnetResamplers old = std::move(resamplers_);
  resamplers_ = std::move(resamplers);
  resamplers_valid_ = true;
  rate_warning_reported_ = false;
  if (recovering) {
    // The dry queue still carries the original resampler delay. Skip the
    // new pair's startup samples instead of adding the delay a second time.
    recompute_path();
    discard_resampler_prefill_ = resamplers_.prefill_frames();
  } else if (reset_model)
    reset_audio_state(boundary_awaiting_input_);
  else {
    recompute_path();
    recompute_latency();
  }
  return old;
}

DpdfnetResamplers DpdfnetProcessor::release_invalid_resamplers() {
  if (resamplers_valid_ ||
      (model_ && sample_rate_ != static_cast<uint32_t>(model_->sample_rate())))
    return {};
  DpdfnetResamplers old = std::move(resamplers_);
  resamplers_valid_ = true;
  rate_warning_reported_ = false;
  recompute_path();
  recompute_latency();
  return old;
}

void DpdfnetProcessor::set_format(uint32_t sample_rate, size_t channels) {
  channels = std::clamp<size_t>(channels, 1, DPDFNET_MAX_AUDIO_PLANES);
  if (sample_rate == sample_rate_ && channels == channels_)
    return;
  if (model_ && (sample_rate != static_cast<uint32_t>(model_->sample_rate()) ||
                 resamplers_))
    resamplers_valid_ = false;
  sample_rate_ = sample_rate;
  channels_ = channels;
  lfe_channel_ = lfe_channel_for(channels);
  rate_warning_reported_ = false;
  reset_audio_state();
}

bool DpdfnetProcessor::set_controls(const DpdfnetControls &controls,
                                    DpdfnetBoundaryStorage *spare) {
  const bool stream_boundary =
      controls.input_channel != controls_.input_channel;
  controls_ = controls;
  controls_.wet_mix = std::clamp(controls_.wet_mix, 0.0, 1.0);
  controls_.attenuation_limit_db =
      std::clamp(controls_.attenuation_limit_db, 0.0, 60.0);
  recompute_mix();
  if (stream_boundary) {
    save_pending_audio(spare);
    reset_audio_state(true);
  }
  return stream_boundary;
}

void DpdfnetProcessor::reset_state(DpdfnetBoundaryStorage *spare) {
  save_pending_audio(spare);
  disable_reason_ = DpdfnetDisableReason::None;
  capacity_recovery_pending_ = false;
  consecutive_failures_ = 0;
  oversized_packets_ = 0;
  capacity_failures_ = 0;
  timestamp_discontinuities_ = 0;
  discontinuity_pending_ = false;
  process_error_reported_ = false;
  last_error_.fill(0);
  reset_audio_state(true);
}

void DpdfnetProcessor::reset_stream() { reset_audio_state(); }

void DpdfnetProcessor::clear_boundary_audio() {
  for (auto &plane : boundary_audio_)
    plane.clear();
  boundary_packets_.clear();
  boundary_packet_offset_ = 0;
  boundary_awaiting_input_ = false;
}

bool DpdfnetBoundaryStorage::fits(
    const DpdfnetBoundaryCapacity &capacity) const {
  for (size_t ch = 0; ch < audio.size(); ++ch) {
    if (audio[ch].size() < capacity.samples[ch])
      return false;
  }
  return packets.size() >= capacity.packets;
}

void DpdfnetBoundaryStorage::prepare(const DpdfnetBoundaryCapacity &capacity) {
  const auto grow = [](auto &buffer, size_t needed) {
    if (buffer.size() < needed)
      buffer.resize(std::max(needed, 2 * buffer.size()));
  };
  for (size_t ch = 0; ch < audio.size(); ++ch)
    grow(audio[ch], capacity.samples[ch]);
  grow(packets, capacity.packets);
}

DpdfnetBoundaryCapacity DpdfnetProcessor::boundary_growth() const {
  DpdfnetBoundaryCapacity growth;
  const size_t pending = realtime_.dry_buffers[0].size();
  if (!have_timestamp_ || !pending)
    return growth;
  // A newly processed packet may join the tail before it is drained.
  const size_t frames =
      boundary_audio_[0].size() + pending + MAX_AUDIO_PACKET_FRAMES;
  // While waiting for new resamplers, even one-sample packets can replace
  // the whole tail. Leave room for one more packet before draining it.
  const size_t packets = boundary_audio_[0].size() + pending + 1;
  for (size_t ch = 0; ch < channels_; ++ch) {
    if (boundary_audio_[ch].capacity() < frames)
      growth.samples[ch] = frames;
  }
  if (boundary_packets_.capacity() < packets)
    growth.packets = packets;
  return growth;
}

void DpdfnetProcessor::save_pending_audio(DpdfnetBoundaryStorage *spare) {
  if (!have_timestamp_)
    return;
  boundary_awaiting_input_ = true;
  boundary_next_timestamp_ = expected_timestamp_;
  const size_t pending = realtime_.dry_buffers[0].size();
  if (!pending)
    return;
  DpdfnetBoundaryStorage local;
  if (!spare) {
    local.prepare(boundary_growth());
    spare = &local;
  }
  boundary_packets_.use_storage(spare->packets);
  for (size_t ch = 0; ch < channels_; ++ch)
    boundary_audio_[ch].use_storage(spare->audio[ch]);
  size_t remaining = pending;
  while (!realtime_.info_queue.empty()) {
    auto packet = take_packet_info(realtime_.info_queue, output_packet_offset_,
                                   realtime_.info_queue.front().frames -
                                       output_packet_offset_,
                                   sample_rate_);
    packet.timestamp -= std::min(packet.timestamp, output_latency_ns_);
    boundary_packets_.push_reserved(packet);
    remaining -= packet.frames;
  }
  // At the start of a resampled stream, timestamps accompany the delayed
  // samples. The last prefill_frames of captured dry audio are still queued.
  if (remaining) {
    const uint64_t duration = remaining * NS_PER_SECOND / sample_rate_;
    boundary_packets_.push_reserved(
        {static_cast<uint32_t>(remaining),
         expected_timestamp_ - std::min(expected_timestamp_, duration)});
  }
  for (size_t ch = 0; ch < channels_; ++ch) {
    auto &dry = realtime_.dry_buffers[ch];
    // A fault already committed the prefix to passthrough. Only silence
    // the newer input whose processing this change interrupts.
    size_t keep = controls_.bypass ? pending : dry_prefix_;
    while (!dry.empty()) {
      const auto count =
          std::min<size_t>(keep ? keep : dry.size(), MAX_AUDIO_PACKET_FRAMES);
      const float *samples = realtime_.zero_scratch.data();
      if (keep) {
        realtime_.dry_scratch.resize(count);
        dry.peek(realtime_.dry_scratch.data(), count);
        samples = realtime_.dry_scratch.data();
        keep -= count;
      }
      boundary_audio_[ch].push_reserved(samples, count);
      dry.pop(count);
    }
  }
}

bool DpdfnetProcessor::emit_boundary_audio(DpdfnetProcessResult &result,
                                           uint32_t limit) {
  if (boundary_packets_.empty())
    return true;
  if (result.frames) {
    if (!boundary_packets_.try_push({result.frames, result.timestamp}))
      return false;
    for (size_t ch = 0; ch < channels_; ++ch) {
      if (!boundary_audio_[ch].try_push(result.data[ch], result.frames))
        return false;
    }
  }
  const auto available =
      static_cast<uint32_t>(std::min<size_t>(boundary_audio_[0].size(), limit));
  const auto info = take_packet_info(boundary_packets_, boundary_packet_offset_,
                                     available, sample_rate_);
  result.disposition = DpdfnetDisposition::Processed;
  result.frames = info.frames;
  result.timestamp = info.timestamp;
  for (size_t ch = 0; ch < channels_; ++ch) {
    auto &output = output_storage_[ch];
    output.resize(info.frames);
    boundary_audio_[ch].peek(output.data(), info.frames);
    boundary_audio_[ch].pop(info.frames);
    result.data[ch] = output.data();
  }
  return true;
}

bool DpdfnetProcessor::resampler_matches(uint32_t native_rate,
                                         int model_rate) const {
  return resamplers_valid_ && resamplers_ &&
         resamplers_.native_rate_ == native_rate &&
         resamplers_.model_rate_ == model_rate;
}

void DpdfnetProcessor::reset_audio_state(bool keep_boundary) {
  if (!keep_boundary)
    clear_boundary_audio();
  reset_processing();
  recompute_latency();
  for (auto &buffer : realtime_.dry_buffers)
    buffer.clear();
  realtime_.info_queue.clear();
  dry_prefix_ = 0;
  output_packet_offset_ = 0;
  expected_timestamp_ = 0;
  have_timestamp_ = false;

  if (resample_path_ && resamplers_.prefill_frames_) {
    for (size_t channel = 0; channel < channels_; ++channel)
      realtime_.dry_buffers[channel].try_push(realtime_.zero_scratch.data(),
                                              resamplers_.prefill_frames_);
  }
}

// A processing fault invalidates the model and wet audio, but the captured
// samples and their timestamps are still needed for delayed passthrough.
void DpdfnetProcessor::reset_processing() {
  switch_fading_ = false;
  discard_resampler_prefill_ = 0;
  recompute_path();
  realtime_.input_mono.clear();
  realtime_.output_mono.clear();
  emitted_since_reset_ = false;
  mix_ramp_remaining_ = 0;
  if (model_)
    model_->reset();
  if (stft_)
    stft_->reset();
  noisy_history_offset_ = 0;
  warmup_hops_ = model_ ? model_->output_delay_hops() : 0;
  bridge_hops_ = 0;
  input_energies_.fill(0.0);
  depth_steps_ = disable_reason_ == DpdfnetDisableReason::RealtimeOverload
                     ? 0
                     : fade_in_hops_ * fade_out_hops_;
}

void DpdfnetProcessor::recompute_mix() {
  attenuation_alpha_ = dpdfnet_db_to_amp(-controls_.attenuation_limit_db);
  const float dry = controls_.bypass
                        ? 1.0f
                        : static_cast<float>((1.0 - controls_.wet_mix) *
                                             controls_.output_gain);
  const float wet =
      controls_.bypass
          ? 0.0f
          : static_cast<float>(controls_.wet_mix * controls_.output_gain);
  if (dry == dry_gain_ && wet == wet_gain_)
    return;
  // Retarget from the last emitted gains, even midway through another ramp.
  const float current_dry = dry_gain_ + mix_ramp_remaining_ * dry_step_;
  const float current_wet = wet_gain_ + mix_ramp_remaining_ * wet_step_;
  dry_gain_ = dry;
  wet_gain_ = wet;
  if (emitted_since_reset_) {
    mix_ramp_remaining_ = std::max(1u, sample_rate_ / 100); // 10 ms
    dry_step_ = (current_dry - dry) / mix_ramp_remaining_;
    wet_step_ = (current_wet - wet) / mix_ramp_remaining_;
  }
}

void DpdfnetProcessor::recompute_path() {
  resample_path_ = model_ && resamplers_valid_ && resamplers_ &&
                   resamplers_.native_rate_ == sample_rate_ &&
                   resamplers_.model_rate_ == model_->sample_rate();
}

void DpdfnetProcessor::recompute_latency() {
  // Model startup output is discarded, so packet timestamps already identify
  // the enhanced samples. Only the resampler's retained samples remain ahead
  // of the original input, mirrored by the dry lane's zero prefill.
  output_latency_ns_ = resample_path_ ? resamplers_.delay_ns_ : 0;
}

bool DpdfnetProcessor::timestamp_jump(uint64_t timestamp) const {
  if (!have_timestamp_)
    return false;
  const uint64_t diff = timestamp > expected_timestamp_
                            ? timestamp - expected_timestamp_
                            : expected_timestamp_ - timestamp;
  return diff >= MAX_TIMESTAMP_DEVIATION_NS;
}

size_t DpdfnetProcessor::to_model_frames(size_t native_frames) const {
  const auto num = native_frames * static_cast<size_t>(resamplers_.model_rate_);
  const auto den = static_cast<size_t>(resamplers_.native_rate_);
  return (num + den - 1) / den + RESAMPLE_BOUND_SLACK;
}

size_t DpdfnetProcessor::to_native_frames(size_t model_frames) const {
  const auto num = model_frames * static_cast<size_t>(resamplers_.native_rate_);
  const auto den = static_cast<size_t>(resamplers_.model_rate_);
  return (num + den - 1) / den + RESAMPLE_BOUND_SLACK;
}

bool DpdfnetProcessor::buffers_can_accept(uint32_t frames) const {
  if (realtime_.info_queue.size() + 1 > realtime_.info_queue.capacity())
    return false;
  const size_t input_gain = resample_path_ ? to_model_frames(frames) : frames;
  if (realtime_.input_mono.size() + input_gain >
      realtime_.input_mono.capacity())
    return false;
  const size_t synthesis_gain =
      resample_path_
          ? to_native_frames(realtime_.input_mono.size() + input_gain)
          : realtime_.input_mono.size() + frames;
  if (realtime_.output_mono.size() + synthesis_gain >
      realtime_.output_mono.capacity())
    return false;
  for (size_t channel = 0; channel < channels_; ++channel) {
    if (realtime_.dry_buffers[channel].size() + frames >
        realtime_.dry_buffers[channel].capacity())
      return false;
  }
  return true;
}

bool DpdfnetProcessor::dry_buffers_have_frames(uint32_t frames) const {
  for (size_t channel = 0; channel < channels_; ++channel) {
    if (realtime_.dry_buffers[channel].size() < frames)
      return false;
  }
  return true;
}

bool DpdfnetProcessor::push_dry(const DpdfnetAudioPacket &audio) {
  if (!realtime_.info_queue.try_push({audio.frames, audio.timestamp}))
    return false;
  const float *ch0 = audio.data[0];
  for (size_t channel = 0; channel < channels_; ++channel) {
    const float *data = audio.data[channel];
    const float *source =
        data ? data : (ch0 ? ch0 : realtime_.zero_scratch.data());
    if (!realtime_.dry_buffers[channel].try_push(source, audio.frames))
      return false;
  }

  return true;
}

bool DpdfnetProcessor::push_input(const DpdfnetAudioPacket &audio) {
  const float *ch0 = audio.data[0];
  const float *mono = nullptr;
  if (controls_.input_channel >= 0 &&
      static_cast<size_t>(controls_.input_channel) < channels_) {
    const float *selected =
        audio.data[static_cast<size_t>(controls_.input_channel)];
    mono = selected ? selected : (ch0 ? ch0 : realtime_.zero_scratch.data());
  } else {
    realtime_.mono_scratch.resize(audio.frames);
    for (uint32_t frame = 0; frame < audio.frames; ++frame) {
      const float fallback = ch0 ? ch0[frame] : 0.0f;
      float mixed = 0.0f;
      size_t mixed_channels = 0;
      for (size_t channel = 0; channel < channels_; ++channel) {
        const float *data = audio.data[channel];
        if (data) {
          mixed += data[frame];
          ++mixed_channels;
        }
      }
      realtime_.mono_scratch[frame] =
          mixed_channels ? mixed / static_cast<float>(mixed_channels)
                         : fallback;
    }
    mono = realtime_.mono_scratch.data();
  }

  if (!resample_path_) {
    return realtime_.input_mono.try_push(mono, audio.frames);
  }

  uint8_t *out[DPDFNET_MAX_AUDIO_PLANES] = {};
  uint32_t out_frames = 0;
  uint64_t ts_offset = 0;
  const uint8_t *input[DPDFNET_MAX_AUDIO_PLANES] = {
      reinterpret_cast<const uint8_t *>(mono)};
  if (!audio_resampler_resample(resamplers_.input_, out, &out_frames,
                                &ts_offset, input, audio.frames))
    return false;
  if (out_frames)
    return realtime_.input_mono.try_push(
        reinterpret_cast<const float *>(out[0]), out_frames);
  return true;
}

void DpdfnetProcessor::start_model_bridge() {
  bridge_hops_ = model_->output_delay_hops();
  input_energies_.fill(0.0);
}

void DpdfnetProcessor::process_available_hops(DpdfnetProcessResult &result) {
  const size_t hop_size = static_cast<size_t>(model_->hop_size());
  const size_t window_size = static_cast<size_t>(model_->n_fft());
  const size_t spec_n = model_->spectrum_size();
  const int full_depth = fade_in_hops_ * fade_out_hops_;
  const bool paused = disable_reason_ != DpdfnetDisableReason::None;
  // An overload pause keeps the STFT lanes running, so latency and timeline
  // stay the same, and fades suppression out on the model before stopping it.
  // Each hop moves the depth one step toward none while paused and toward
  // full while the model produces output, so a retry that lands mid-fade
  // turns it around. Every step is a setting of the suppression limit, which
  // moves evenly in dB. A pause stops the model at once when no enhanced audio
  // can be heard: nothing has gone out since the last reset, or Bypass, a 0%
  // mix, or a 0 dB limit hides the model.
  const bool enhancement_heard =
      (wet_gain_ != 0.0f || (mix_ramp_remaining_ && wet_step_ != 0.0f)) &&
      attenuation_alpha_ < 1.0f;

  while (realtime_.input_mono.size() >= window_size) {
    if (paused || switch_fading_) {
      if (!emitted_since_reset_ || !enhancement_heard)
        depth_steps_ = 0;
      depth_steps_ = std::max(0, depth_steps_ - fade_in_hops_);
      // The first fully dry hop already belongs to the new model's lookahead.
      if (switch_fading_ && !depth_steps_) {
        if (result.previous_model_hops)
          result.model_handoff_ns = os_gettime_ns();
        switch_fading_ = false;
        start_model_bridge();
      }
    }
    auto &engine = switch_fading_ ? *previous_model_ : *model_;
    float *noisy_spec = engine.input_spectrum();
    float *enhanced_spec = engine.output_spectrum();
    realtime_.input_mono.peek(realtime_.frame.data(), window_size);
    stft_->analysis(realtime_.frame, noisy_spec);
    const double input_energy = spectrum_energy(noisy_spec, spec_n);
    // Digital silence, as from a noise gate, drags the model's running level
    // estimate far below any microphone, and the model then cuts the next word.
    if (input_energy > 0.0 &&
        *std::max_element(input_energies_.begin(), input_energies_.end()) ==
            0.0)
      engine.reset();
    input_energies_[input_energy_index_] = input_energy;
    input_energy_index_ = (input_energy_index_ + 1) % input_energies_.size();
    const bool run_model = !paused || depth_steps_ > 0;
    if (run_model) {
      ++result.inference_hops;
      if (switch_fading_)
        ++result.previous_model_hops;
      engine.enhance();
      const double loudest_input =
          *std::max_element(input_energies_.begin(), input_energies_.end());
      if (spectrum_energy(enhanced_spec, spec_n) >
          max_output_energy(loudest_input, window_size))
        throw std::runtime_error("DPDFNet model output far exceeded its input");
    }
    float *delayed_spec = realtime_.noisy_history.empty()
                              ? noisy_spec
                              : realtime_.noisy_history.data() +
                                    noisy_history_offset_;
    const bool model_output = run_model && !bridge_hops_;
    if (!paused && !switch_fading_ && !warmup_hops_ && model_output)
      depth_steps_ = std::min(full_depth, depth_steps_ + fade_out_hops_);
    if (warmup_hops_) {
      // Startup output is discarded.
    } else if (model_output) {
      float alpha = attenuation_alpha_;
      if (depth_steps_ < full_depth)
        alpha = std::pow(alpha, static_cast<float>(depth_steps_) /
                                    static_cast<float>(full_depth));
      const float beta = 1.0f - alpha;
      for (size_t i = 0; i < spec_n; ++i)
        enhanced_spec[i] = alpha * delayed_spec[i] + beta * enhanced_spec[i];
    } else {
      std::copy(delayed_spec, delayed_spec + spec_n, enhanced_spec);
    }
    if (delayed_spec != noisy_spec)
      std::copy(noisy_spec, noisy_spec + spec_n, delayed_spec);
    if (!realtime_.noisy_history.empty())
      noisy_history_offset_ =
          (noisy_history_offset_ + spec_n) % realtime_.noisy_history.size();
    if (bridge_hops_)
      --bridge_hops_;
    if (warmup_hops_) {
      --warmup_hops_;
      realtime_.input_mono.pop(hop_size);
      ++result.processed_hops;
      if (run_model)
        count_clean_hop();
      continue;
    }
    stft_->synthesis(enhanced_spec, realtime_.enhanced_hop);

    if (resample_path_) {
      uint8_t *out[DPDFNET_MAX_AUDIO_PLANES] = {};
      uint32_t out_frames = 0;
      uint64_t ts_offset = 0;
      const uint8_t *input[DPDFNET_MAX_AUDIO_PLANES] = {
          reinterpret_cast<const uint8_t *>(realtime_.enhanced_hop.data())};
      if (!audio_resampler_resample(resamplers_.output_, out, &out_frames,
                                    &ts_offset, input,
                                    static_cast<uint32_t>(hop_size)))
        throw std::runtime_error("output resampling failed");
      if (out_frames &&
          !realtime_.output_mono.try_push(
              reinterpret_cast<const float *>(out[0]), out_frames))
        throw std::runtime_error("output buffer capacity exceeded");
    } else {
      if (!realtime_.output_mono.try_push(realtime_.enhanced_hop.data(),
                                          hop_size))
        throw std::runtime_error("output buffer capacity exceeded");
    }
    realtime_.input_mono.pop(hop_size);
    ++result.processed_hops;
    emitted_since_reset_ = true;
    if (run_model)
      count_clean_hop();
  }
}

// Counts a hop the model ran once it has fully gone through, so it counts even
// when a later hop in the same callback fails.
void DpdfnetProcessor::count_clean_hop() {
  if (!consecutive_failures_)
    return;
  if (++healthy_hops_ >= recovery_hops_) {
    consecutive_failures_ = 0;
    process_error_reported_ = false;
  }
}

void DpdfnetProcessor::pop_output_packet(DpdfnetProcessResult &result,
                                         uint32_t input_frames) {
  if (discard_resampler_prefill_) {
    const size_t skip =
        std::min(discard_resampler_prefill_, realtime_.output_mono.size());
    realtime_.output_mono.pop(skip);
    discard_resampler_prefill_ -= skip;
  }
  // Pace queued original audio through warmup. Once the model produces
  // output, a single packet can contain the last dry and first wet samples.
  const size_t wet_frames = realtime_.output_mono.size();
  const auto available = static_cast<uint32_t>(
      std::min<size_t>(dry_prefix_ + wet_frames,
                       wet_frames ? MAX_AUDIO_PACKET_FRAMES : input_frames));
  if (!available || realtime_.info_queue.empty() ||
      !dry_buffers_have_frames(available)) {
    result.disposition = DpdfnetDisposition::Pending;
    return;
  }

  const auto info = take_packet_info(
      realtime_.info_queue, output_packet_offset_, available, sample_rate_);

  const auto prefix =
      static_cast<uint32_t>(std::min<size_t>(dry_prefix_, info.frames));
  dry_prefix_ -= prefix;
  const uint32_t frames = info.frames - prefix;
  if (frames) {
    realtime_.enhanced_scratch.resize(frames);
    realtime_.output_mono.peek(realtime_.enhanced_scratch.data(), frames);
    realtime_.output_mono.pop(frames);
  }

  result.disposition = DpdfnetDisposition::Processed;
  result.frames = info.frames;
  result.timestamp = info.timestamp > output_latency_ns_
                         ? info.timestamp - output_latency_ns_
                         : 0;

  const uint32_t ramp_frames = std::min(frames, mix_ramp_remaining_);
  const bool need_dry = ramp_frames || dry_gain_ != 0.0f;
  if (need_dry)
    realtime_.dry_scratch.resize(frames);

  for (size_t channel = 0; channel < channels_; ++channel) {
    auto &storage = output_storage_[channel];
    storage.resize(info.frames);
    result.data[channel] = storage.data();
    auto &buffer = realtime_.dry_buffers[channel];
    if (prefix) {
      buffer.peek(storage.data(), prefix);
      buffer.pop(prefix);
      if (!frames)
        continue;
    }
    float *output = storage.data() + prefix;
    if (need_dry)
      buffer.peek(realtime_.dry_scratch.data(), frames);
    buffer.pop(frames);

    for (uint32_t i = 0; i < ramp_frames; ++i) {
      const uint32_t left = mix_ramp_remaining_ - i - 1;
      const float dry = dry_gain_ + left * dry_step_;
      const float wet = wet_gain_ + left * wet_step_;
      output[i] = realtime_.dry_scratch[i] * dry;
      if (channel != lfe_channel_)
        output[i] += realtime_.enhanced_scratch[i] * wet;
    }
    if (controls_.bypass) {
      std::copy(realtime_.dry_scratch.begin() + ramp_frames,
                realtime_.dry_scratch.end(), output + ramp_frames);
    } else if (channel == lfe_channel_) {
      // The enhanced voice stays out of the LFE channel, which keeps only
      // the dry share of its own input.
      if (dry_gain_ != 0.0f) {
        for (uint32_t frame = ramp_frames; frame < frames; ++frame)
          output[frame] = realtime_.dry_scratch[frame] * dry_gain_;
      } else {
        std::fill(output + ramp_frames, output + frames, 0.0f);
      }
    } else if (dry_gain_ != 0.0f) {
      for (uint32_t frame = ramp_frames; frame < frames; ++frame) {
        output[frame] = realtime_.enhanced_scratch[frame] * wet_gain_ +
                        realtime_.dry_scratch[frame] * dry_gain_;
      }
    } else if (wet_gain_ == 1.0f) {
      std::copy(realtime_.enhanced_scratch.begin() + ramp_frames,
                realtime_.enhanced_scratch.end(), output + ramp_frames);
    } else {
      for (uint32_t frame = ramp_frames; frame < frames; ++frame)
        output[frame] = realtime_.enhanced_scratch[frame] * wet_gain_;
    }
  }
  mix_ramp_remaining_ -= ramp_frames;
}

DpdfnetProcessResult DpdfnetProcessor::failure_result(const char *message) {
  const bool retiring = switch_fading_;
  const bool report = retiring || !process_error_reported_;
  if (!retiring) {
    ++consecutive_failures_;
    healthy_hops_ = 0;
    std::snprintf(last_error_.data(), last_error_.size(), "%s", message);
    process_error_reported_ = true;
  }
  const bool opened = consecutive_failures_ >= MAX_CONSECUTIVE_FAILURES;
  if (opened)
    disable_reason_ = DpdfnetDisableReason::RepeatedProcessingFailures;
  const bool needs_fresh_resamplers = resample_path_;
  if (needs_fresh_resamplers) {
    resamplers_valid_ = false;
    rate_warning_reported_ = true;
  }
  reset_processing();

  DpdfnetProcessResult result;
  result.disposition = DpdfnetDisposition::Passthrough;
  result.event =
      opened ? DpdfnetEvent::CircuitOpened
             : (report ? DpdfnetEvent::ProcessingFailure : DpdfnetEvent::None);
  result.resampler_refresh_needed = needs_fresh_resamplers && !opened;
  if (result.event != DpdfnetEvent::None)
    std::snprintf(result.message.data(), result.message.size(), "%s%s",
                  retiring ? "outgoing model: " : "", message);
  return result;
}

DpdfnetProcessResult DpdfnetProcessor::capacity_failure_result(uint32_t frames,
                                                               bool oversized) {
  uint64_t &counter = oversized ? oversized_packets_ : capacity_failures_;
  const bool report = counter == 0;
  if (counter != std::numeric_limits<uint64_t>::max())
    ++counter;

  const bool needs_fresh_resamplers =
      !capacity_recovery_pending_ && resample_path_;
  if (needs_fresh_resamplers) {
    resamplers_valid_ = false;
    rate_warning_reported_ = true;
  }
  if (!capacity_recovery_pending_)
    reset_processing();
  capacity_recovery_pending_ = true;

  DpdfnetProcessResult result;
  result.resampler_refresh_needed = needs_fresh_resamplers;
  if (!report)
    return result;

  result.event = oversized ? DpdfnetEvent::OversizedPacket
                           : DpdfnetEvent::CapacityInvariantFailure;
  if (oversized) {
    std::snprintf(result.message.data(), result.message.size(),
                  "incoming audio packet has %u frames; the realtime limit is "
                  "%u",
                  frames, MAX_AUDIO_PACKET_FRAMES);
  } else {
    std::snprintf(result.message.data(), result.message.size(),
                  "realtime buffers could not accept a %u-frame audio packet",
                  frames);
  }
  return result;
}

bool DpdfnetProcessor::disable_for_realtime_overload(const char *message) {
  if (disable_reason_ != DpdfnetDisableReason::None)
    return false;

  disable_reason_ = DpdfnetDisableReason::RealtimeOverload;
  std::snprintf(overload_error_.data(), overload_error_.size(), "%s", message);
  return true;
}

bool DpdfnetProcessor::resume_after_overload() {
  if (disable_reason_ != DpdfnetDisableReason::RealtimeOverload)
    return false;

  disable_reason_ = DpdfnetDisableReason::None;
  overload_error_.fill(0);
  // The model kept running through an unfinished fade-out, so it continues in
  // place. Otherwise it restarts without the audio already in its delay line,
  // and its first output_delay_hops outputs are replaced with the noisy
  // spectrum.
  if (model_ && depth_steps_ == 0) {
    model_->reset();
    start_model_bridge();
  }
  return true;
}

DpdfnetProcessResult
DpdfnetProcessor::process(const DpdfnetAudioPacket &audio) {
  DenormalModeGuard denormal_guard;
  // A non-finite sample can break inference and reach OBS through the dry
  // signal. Silence it before either path sees it.
  for (size_t ch = 0; ch < channels_; ++ch) {
    float *samples = audio.data[ch];
    if (samples)
      std::replace_if(
          samples, samples + audio.frames,
          [](float x) { return !std::isfinite(x); }, 0.0f);
  }
  DpdfnetProcessResult result = process_packet(audio);
  if (audio.frames && result.disposition == DpdfnetDisposition::Passthrough)
    pass_through(audio, result);
  // A failure in the same callback does not hide the jump: it is reported on
  // the first result with no other event.
  if (discontinuity_pending_ && result.event == DpdfnetEvent::None) {
    result.event = DpdfnetEvent::TimestampDiscontinuity;
    result.message = discontinuity_message_;
    discontinuity_pending_ = false;
  }
  return result;
}

void DpdfnetProcessor::pass_through(const DpdfnetAudioPacket &audio,
                                    DpdfnetProcessResult &result) {
  if (timestamp_jump(audio.timestamp))
    reset_audio_state();
  if (boundary_packets_.empty() &&
      (!have_timestamp_ || realtime_.dry_buffers[0].empty())) {
    // Direct audio ends at the next capture boundary, even when the
    // stream started in passthrough. Do not replay the resampler prefill.
    if (model_ && sample_rate_ &&
        sample_rate_ != static_cast<uint32_t>(model_->sample_rate())) {
      boundary_awaiting_input_ = true;
      boundary_next_timestamp_ =
          audio.timestamp + audio.frames * NS_PER_SECOND / sample_rate_;
    }
    return;
  }

  // A callback can return just one packet. Shift the incoming samples
  // through the existing delay, keeping its tail for the next callback.
  // For oversized packets, reuse OBS's storage one bounded block at a time.
  const bool in_place = audio.frames > MAX_AUDIO_PACKET_FRAMES;
  uint64_t first_timestamp = 0;
  for (uint32_t offset = 0; offset < audio.frames;) {
    DpdfnetAudioPacket block = audio;
    block.frames = std::min(audio.frames - offset, MAX_AUDIO_PACKET_FRAMES);
    block.timestamp += offset * NS_PER_SECOND / sample_rate_;
    for (size_t ch = 0; ch < channels_; ++ch)
      if (block.data[ch])
        block.data[ch] += offset;
    if (!push_dry(block)) {
      reset_audio_state();
      return;
    }
    dry_prefix_ = realtime_.dry_buffers[0].size();
    pop_output_packet(result, block.frames);
    if (!emit_boundary_audio(result, block.frames)) {
      reset_audio_state();
      return;
    }
    if (!offset)
      first_timestamp = result.timestamp;
    if (in_place) {
      for (size_t ch = 0; ch < channels_; ++ch)
        if (block.data[ch])
          std::copy_n(result.data[ch], block.frames, block.data[ch]);
    }
    offset += block.frames;
  }
  have_timestamp_ = true;
  expected_timestamp_ =
      audio.timestamp + audio.frames * NS_PER_SECOND / sample_rate_;
  result.disposition = DpdfnetDisposition::DelayedPassthrough;
  result.frames = audio.frames;
  result.timestamp = first_timestamp;
  if (in_place)
    result.data = audio.data;
}

DpdfnetProcessResult
DpdfnetProcessor::process_packet(const DpdfnetAudioPacket &audio) {
  DpdfnetProcessResult result;
  if (!audio.frames || !model_ || !stft_)
    return result;

  if (boundary_awaiting_input_) {
    const uint64_t diff = audio.timestamp > boundary_next_timestamp_
                              ? audio.timestamp - boundary_next_timestamp_
                              : boundary_next_timestamp_ - audio.timestamp;
    if (diff >= MAX_TIMESTAMP_DEVIATION_NS) {
      clear_boundary_audio();
    } else if (resample_path_) {
      // The old tail ends at this capture boundary. The fresh resamplers'
      // leading samples precede it and must not be emitted a second time.
      discard_resampler_prefill_ = resamplers_.prefill_frames();
      for (size_t ch = 0; ch < channels_; ++ch)
        realtime_.dry_buffers[ch].clear();
      output_latency_ns_ = 0;
    }
    boundary_awaiting_input_ = false;
  }

  if (disable_reason_ == DpdfnetDisableReason::RepeatedProcessingFailures)
    return result;
  if (audio.frames > MAX_AUDIO_PACKET_FRAMES)
    return capacity_failure_result(audio.frames, true);

  if (sample_rate_ != static_cast<uint32_t>(model_->sample_rate()) &&
      !resample_path_) {
    if (!rate_warning_reported_) {
      result.event = DpdfnetEvent::RateMismatch;
      std::snprintf(result.message.data(), result.message.size(),
                    "OBS sample rate is %u Hz but the model is %d Hz",
                    sample_rate_, model_->sample_rate());
      rate_warning_reported_ = true;
    }
    return result;
  }

  if (timestamp_jump(audio.timestamp)) {
    const double moved_ms =
        (audio.timestamp > expected_timestamp_
             ? audio.timestamp - expected_timestamp_
             : expected_timestamp_ - audio.timestamp) /
        1e6;
    if (timestamp_discontinuities_ == 0) {
      discontinuity_pending_ = true;
      std::snprintf(discontinuity_message_.data(),
                    discontinuity_message_.size(),
                    "audio timestamps moved %.1f ms from the expected time",
                    moved_ms);
    }
    if (timestamp_discontinuities_ != std::numeric_limits<uint64_t>::max())
      ++timestamp_discontinuities_;
    const bool needs_fresh_resamplers = resample_path_;
    if (needs_fresh_resamplers)
      resamplers_valid_ = false;
    reset_audio_state();
    if (needs_fresh_resamplers) {
      rate_warning_reported_ = true;
      result.event = DpdfnetEvent::ResamplerRefreshNeeded;
      std::snprintf(result.message.data(), result.message.size(),
                    "audio timestamps moved %.1f ms from the expected time, "
                    "which invalidated the stateful resamplers",
                    moved_ms);
      result.resampler_refresh_needed = true;
      // This event is logged on every jump and already carries it.
      discontinuity_pending_ = false;
      return result;
    }
  }
  if (!buffers_can_accept(audio.frames)) {
    return capacity_failure_result(audio.frames, false);
  }

  if (!push_input(audio))
    return failure_result("input resampling failed");
  capacity_recovery_pending_ = false;

  try {
    process_available_hops(result);
  } catch (const std::exception &ex) {
    // The work done before the failure still took time on the audio thread.
    DpdfnetProcessResult failure = failure_result(ex.what());
    failure.processed_hops = result.processed_hops;
    failure.inference_hops = result.inference_hops;
    failure.previous_model_hops = result.previous_model_hops;
    failure.model_handoff_ns = result.model_handoff_ns;
    return failure;
  }

  if (!push_dry(audio))
    return capacity_failure_result(audio.frames, false);
  have_timestamp_ = true;
  expected_timestamp_ =
      audio.timestamp + audio.frames * NS_PER_SECOND / sample_rate_;
  pop_output_packet(result, audio.frames);
  // Pace the saved tail through warmup. When fresh output arrives, drain
  // any remaining tail so a shorter model delay can take effect.
  if (!emit_boundary_audio(result, result.frames ? MAX_AUDIO_PACKET_FRAMES
                                                 : audio.frames))
    return capacity_failure_result(audio.frames, false);
  return result;
}

DpdfnetProcessorState DpdfnetProcessor::state() const {
  DpdfnetProcessorState result;
  result.has_model = static_cast<bool>(model_);
  result.resampling = resample_path_;
  result.bypass = controls_.bypass;
  result.disable_reason = disable_reason_;
  result.processing_disabled = disable_reason_ != DpdfnetDisableReason::None;
  result.resampler_refresh_required = model_ && !resamplers_valid_;
  result.capacity_recovery_pending = capacity_recovery_pending_;
  result.sample_rate = sample_rate_;
  result.channels = channels_;
  result.consecutive_failures = consecutive_failures_;
  result.oversized_packets = oversized_packets_;
  result.capacity_failures = capacity_failures_;
  result.timestamp_discontinuities = timestamp_discontinuities_;
  result.last_error = disable_reason_ == DpdfnetDisableReason::RealtimeOverload
                          ? overload_error_
                          : last_error_;
  if (model_) {
    result.model_rate = model_->sample_rate();
    result.n_fft = model_->n_fft();
    result.hop_size = model_->hop_size();
    result.output_delay_hops = model_->output_delay_hops();
  }
  return result;
}

DpdfnetProcessorSnapshot DpdfnetProcessor::snapshot() const {
  return make_dpdfnet_snapshot(state(), model_.get());
}

DpdfnetProcessorSnapshot
make_dpdfnet_snapshot(const DpdfnetProcessorState &state,
                      const DpdfnetInference *model) {
  DpdfnetProcessorSnapshot result;
  result.has_model = state.has_model;
  result.resampling = state.resampling;
  result.bypass = state.bypass;
  result.processing_disabled = state.processing_disabled;
  result.disable_reason = state.disable_reason;
  result.resampler_refresh_required = state.resampler_refresh_required;
  result.capacity_recovery_pending = state.capacity_recovery_pending;
  result.sample_rate = state.sample_rate;
  result.channels = state.channels;
  result.model_rate = state.model_rate;
  result.n_fft = state.n_fft;
  result.hop_size = state.hop_size;
  result.consecutive_failures = state.consecutive_failures;
  result.oversized_packets = state.oversized_packets;
  result.capacity_failures = state.capacity_failures;
  result.timestamp_discontinuities = state.timestamp_discontinuities;
  result.last_error = state.last_error.data();
  if (model) {
    result.model_path = model->path().u8string();
    result.model_name = model->name();
  }
  return result;
}

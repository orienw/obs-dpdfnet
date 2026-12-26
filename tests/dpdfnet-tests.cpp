// SPDX-License-Identifier: GPL-2.0-or-later

#include "../src/dpdfnet-processor.hpp"
#include "../src/dpdfnet-realtime-guard.hpp"
#include "../src/dpdfnet-settings.hpp"
#include "../src/ring.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr uint64_t NS_PER_SECOND = 1000000000ULL;

class TestFailure : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

void require(bool condition, std::string_view message) {
  if (!condition)
    throw TestFailure(std::string(message));
}

bool nearly_equal(float left, float right, float tolerance = 1e-6f) {
  return std::fabs(left - right) <= tolerance;
}

DpdfnetProcessor make_processor(const std::string &model_path,
                                uint32_t sample_rate = 48000,
                                size_t channels = 1) {
  DpdfnetProcessor processor;
  processor.set_format(sample_rate, channels);
  auto model = prepare_dpdfnet_model(model_path);
  const int model_rate = model.model->sample_rate();
  const int model_hop = model.model->hop_size();
  processor.replace_model(std::move(model));
  if (sample_rate != static_cast<uint32_t>(model_rate)) {
    processor.replace_resamplers(
        prepare_dpdfnet_resamplers(sample_rate, model_rate, model_hop));
  }
  return processor;
}

void test_native_instances(const std::string &path, DpdfnetBackend backend) {
  auto first = create_dpdfnet_model(std::filesystem::u8path(path), backend);
  if (!dpdfnet_ceva_available()) {
    require(first->backend() == DpdfnetBackend::Onnx,
            "CPU or build fallback failed");
    first->enhance();
    return;
  }
  auto second = create_dpdfnet_model(std::filesystem::u8path(path), backend);
  require(first->backend() == backend && second->backend() == backend,
          "native model unavailable on a supported CPU");
  const auto run = [](DpdfnetInference &model, unsigned seed) {
    std::vector<float> trace;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> sample(-0.25f, 0.25f);
    for (int hop = 0; hop < 32; ++hop) {
      for (size_t i = 0; i < model.spectrum_size(); ++i)
        model.input_spectrum()[i] = sample(rng);
      model.enhance();
      trace.insert(trace.end(), model.output_spectrum(),
                   model.output_spectrum() + model.spectrum_size());
    }
    const auto &state = model.recurrent_state();
    trace.insert(trace.end(), state.begin(), state.end());
    return trace;
  };
  const auto initial = first->recurrent_state();
  const auto expected_a = run(*first, 7);
  const auto expected_b = run(*second, 21);
  require(expected_a != expected_b,
          "native test inputs produced identical traces");
  first->reset();
  second->reset();
  require(first->recurrent_state() == initial &&
              second->recurrent_state() == initial,
          "reset did not restore the native normalization state");
  auto parallel_a =
      std::async(std::launch::async, [&] { return run(*first, 7); });
  const auto parallel_b = run(*second, 21);
  require(parallel_a.get() == expected_a && parallel_b == expected_b,
          "concurrent native outputs or states differed from serial execution");
}

void test_ring() {
  Ring<int> ring;
  ring.reserve(7);
  std::deque<int> expected;
  for (int round = 0; round < 1000; ++round) {
    const int value = round * 3 + 1;
    ring.push(value);
    expected.push_back(value);
    if (round % 3 == 0) {
      require(ring.front() == expected.front(), "ring front diverged");
      ring.pop(1);
      expected.pop_front();
    }
    require(ring.size() == expected.size(), "ring size diverged");
  }

  std::vector<int> actual(expected.size());
  ring.peek(actual.data(), actual.size());
  require(std::equal(actual.begin(), actual.end(), expected.begin()),
          "ring wraparound order diverged");
  ring.clear();
  require(ring.empty(), "ring clear failed");

  Ring<int> realtime_ring;
  realtime_ring.reserve(2);
  const int values[] = {4, 5};
  require(realtime_ring.try_push(values, 2),
          "ring rejected an in-capacity realtime push");
  require(!realtime_ring.try_push(6),
          "ring grew during an over-capacity realtime push");
  require(realtime_ring.capacity() == 2 && realtime_ring.size() == 2,
          "failed realtime push changed the ring");
}

void test_realtime_budget_guard() {
  constexpr uint64_t hop_budget = 10'000'000;
  DpdfnetRealtimeBudgetGuard guard;

  const auto exact = guard.observe(hop_budget, 1, 480, 48000);
  require(exact.budget_ns == hop_budget && !exact.tripped,
          "exact realtime budget tripped the overload guard");
  require(guard.debt_ns() == 0,
          "exact realtime budget accumulated overload debt");

  for (size_t hop = 1; hop <= 50; ++hop) {
    const auto observation = guard.observe(2 * hop_budget, 1, 480, 48000);
    require(observation.tripped == (hop == 50),
            "2x realtime load tripped at the wrong point");
    require(observation.debt_ns == hop * hop_budget,
            "overload observation reported the wrong accumulated debt");
  }

  guard.reset();
  for (size_t hop = 1; hop <= 500; ++hop) {
    const auto observation =
        guard.observe(hop_budget + 1'000'000, 1, 480, 48000);
    require(observation.tripped == (hop == 500),
            "sustained 10 percent overload tripped at the wrong point");
  }

  guard.reset();
  require(!guard.observe(200'000'000, 1, 480, 48000).tripped,
          "one scheduling spike opened the overload circuit");
  for (size_t hop = 0; hop < 22; ++hop)
    require(!guard.observe(1'000'000, 1, 480, 48000).tripped,
            "healthy processing tripped while repaying overload debt");
  require(guard.debt_ns() == 0 && guard.observed_audio_ns() == 0,
          "healthy processing did not repay overload debt");

  guard.reset();
  require(!guard.observe(1'000'000'000, 1, 480, 48000).tripped,
          "a one-second stall opened the overload circuit");
  for (size_t hop = 0; hop < 5; ++hop)
    require(!guard.observe(hop_budget + 1'000'000, 1, 480, 48000).tripped,
            "brief overload right after a stall opened the circuit");
  for (size_t hop = 0; hop < 111; ++hop)
    require(!guard.observe(1'000'000, 1, 480, 48000).tripped,
            "healthy processing tripped while repaying a stall");
  require(guard.debt_ns() == 0 && guard.observed_audio_ns() == 0,
          "healthy processing did not repay a one-second stall");

  guard.reset();
  require(!guard.observe(1'000'000'000, 1, 480, 48000).tripped,
          "a one-second stall opened the overload circuit");
  for (size_t hop = 1; hop <= 49; ++hop)
    require(guard.observe(hop_budget + 1'000'000, 1, 480, 48000).tripped ==
                (hop == 49),
            "overload that continued after a stall tripped at the wrong point");

  guard.reset();
  require(!guard.observe(19'000'000, 2, 480, 48000).tripped,
          "multi-hop processing did not receive a multi-hop budget");
  require(guard.debt_ns() == 0,
          "in-budget multi-hop processing accumulated overload debt");

  require(!guard.observe(20'000'000, 1, 480, 48000).tripped,
          "initial overload unexpectedly tripped the guard");
  const uint64_t debt_before_zero_hop = guard.debt_ns();
  require(!guard.observe(UINT64_MAX, 0, 480, 48000).tripped &&
              guard.debt_ns() == debt_before_zero_hop,
          "zero-hop callback changed overload debt");

  guard.reset();
  const auto saturated =
      guard.observe(UINT64_MAX, std::numeric_limits<size_t>::max(),
                    std::numeric_limits<int>::max(), 1);
  require(saturated.budget_ns == UINT64_MAX && !saturated.tripped,
          "realtime budget arithmetic did not saturate safely");

  guard.reset();
  guard.set_probe(true);
  require(guard.probe(), "probe mode was not retained");
  for (size_t hop = 1; hop <= 10; ++hop)
    require(guard.observe(2 * hop_budget, 1, 480, 48000).tripped == (hop == 10),
            "probe mode did not trip 2x realtime load at the tight point");
  guard.reset();
  require(guard.probe(), "guard reset cleared probe mode");
  for (size_t hop = 1; hop <= 100; ++hop)
    require(guard.observe(hop_budget + 1'000'000, 1, 480, 48000).tripped ==
                (hop == 100),
            "probe mode did not trip 10 percent overload at the tight point");
  guard.set_probe(false);
  guard.reset();
  for (size_t hop = 1; hop <= 10; ++hop)
    require(!guard.observe(2 * hop_budget, 1, 480, 48000).tripped,
            "leaving probe mode did not restore the relaxed thresholds");
}

void test_overload_retry_schedule() {
  DpdfnetOverloadRetrySchedule schedule;
  require(schedule.attempts() == 0, "fresh retry schedule reported attempts");
  require(schedule.next_delay_ns() == 10'000'000'000ULL,
          "first retry was not scheduled after 10 s");
  require(schedule.next_delay_ns() == 30'000'000'000ULL,
          "second retry was not scheduled after 30 s");
  require(schedule.next_delay_ns() == 60'000'000'000ULL,
          "third retry was not scheduled after 60 s");
  for (int retry = 0; retry < 100; ++retry)
    require(schedule.next_delay_ns() == 60'000'000'000ULL,
            "later retries did not repeat every 60 s");
  require(schedule.attempts() == 103, "retry schedule miscounted attempts");
  schedule.reset();
  require(schedule.attempts() == 0 &&
              schedule.next_delay_ns() == 10'000'000'000ULL,
          "retry schedule did not restart after reset");
}

void test_model_selection_migration(const std::string &quality_path,
                                    const std::string &low_cpu_path,
                                    const std::filesystem::path &fixtures) {
  const std::string missing_custom =
      (fixtures / "missing-custom-model.onnx").string();
  require(dpdfnet_classify_model_selection(false, "", false, "", quality_path,
                                           low_cpu_path) ==
              DPDFNET_MODEL_QUALITY,
          "new instance did not select the quality model");
  require(dpdfnet_classify_model_selection(false, "", true, quality_path,
                                           quality_path, low_cpu_path) ==
              DPDFNET_MODEL_QUALITY,
          "legacy quality path migration failed");
  require(dpdfnet_classify_model_selection(false, "", true, low_cpu_path,
                                           quality_path, low_cpu_path) ==
              DPDFNET_MODEL_LOW_CPU,
          "legacy low-CPU path migration failed");
  require(dpdfnet_classify_model_selection(false, "", true, missing_custom,
                                           quality_path, low_cpu_path) ==
              DPDFNET_MODEL_CUSTOM,
          "missing custom model path was not preserved");
  require(dpdfnet_classify_model_selection(
              true, DPDFNET_MODEL_CUSTOM, true, quality_path, quality_path,
              low_cpu_path) == DPDFNET_MODEL_CUSTOM,
          "explicit custom selection was overwritten");
  require(dpdfnet_classify_model_selection(
              true, "future-value", true, missing_custom, quality_path,
              low_cpu_path) == DPDFNET_MODEL_CUSTOM,
          "unknown selection discarded a custom path");
  const std::filesystem::path quality(quality_path);
  require(dpdfnet_paths_equivalent(
              (quality.parent_path() / "." / quality.filename()).string(),
              quality_path),
          "filesystem-equivalent model path was not recognized");
}

// OBS hands the filter UTF-8 paths. Windows decodes a narrow path with the
// ANSI code page, so this only fails there, on a directory outside it.
void test_utf8_model_path(const std::filesystem::path &fixtures) {
  const std::string directory_name =
      "obs-dpdfnet-Zo\xC3\xAB-\xE6\xA8\xA1\xE5\x9E\x8B";
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() /
      std::filesystem::u8path(directory_name);
  std::filesystem::create_directories(directory);
  const std::filesystem::path model = directory / "valid_identity.onnx";
  std::filesystem::copy_file(fixtures / "valid_identity.onnx", model,
                             std::filesystem::copy_options::overwrite_existing);
  const std::string utf8_path = model.u8string();
  try {
    auto bundle = prepare_dpdfnet_model(utf8_path);
    require(bundle.model->name() == "valid_identity",
            "UTF-8 model path produced the wrong model name");
    const DpdfnetProcessorSnapshot snapshot =
        make_dpdfnet_snapshot(DpdfnetProcessorState{}, bundle.model.get());
    require(snapshot.model_path == utf8_path,
            "UTF-8 model path did not round-trip through the snapshot");
    require(dpdfnet_paths_equivalent(utf8_path, utf8_path),
            "UTF-8 model path was not equivalent to itself");
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
  std::filesystem::remove_all(directory);
}

void check_packet_drain(const std::string &model_path, uint32_t rate,
                        const std::vector<uint32_t> &sizes, uint64_t gap_ns = 0,
                        uint64_t jitter_ns = 0) {
  DpdfnetProcessor processor;
  processor.set_format(rate, 2);
  processor.replace_model(prepare_dpdfnet_model(model_path));
  const auto *model = processor.model();
  auto resamplers =
      prepare_dpdfnet_resamplers(rate, model->sample_rate(), model->hop_size());
  const size_t prefill = resamplers.prefill_frames();
  const uint64_t latency = resamplers.delay_ns();
  processor.replace_resamplers(std::move(resamplers));
  DpdfnetControls controls;
  controls.bypass = true;
  processor.set_controls(controls);
  std::array<std::deque<float>, 2> expected;
  for (auto &channel : expected)
    channel.resize(prefill, 0.0f);
  std::deque<uint64_t> timestamps;
  uint64_t sent = 0, received = 0, gap = 0;
  uint64_t last_output_timestamp = 0;
  size_t outputs = 0;
  for (size_t index = 0; index < sizes.size(); ++index) {
    const uint32_t frames = sizes[index];
    if (gap_ns && index && index % 9 == 0)
      gap += gap_ns;
    DpdfnetAudioPacket packet;
    packet.frames = frames;
    packet.timestamp = NS_PER_SECOND + sent * NS_PER_SECOND / rate + gap +
                       (index % 2 ? jitter_ns : 0);
    std::array<std::vector<float>, 2> input;
    for (size_t channel = 0; channel < 2; ++channel) {
      input[channel].resize(frames);
      for (size_t i = 0; i < frames; ++i)
        input[channel][i] = static_cast<float>(
            0.05 * std::sin((sent + i) * 0.071 + channel));
      expected[channel].insert(expected[channel].end(), input[channel].begin(),
                               input[channel].end());
      packet.data[channel] = input[channel].data();
    }
    for (uint64_t i = 0; i < frames; ++i)
      timestamps.push_back(packet.timestamp + i * NS_PER_SECOND / rate - latency);
    sent += frames;
    const auto result = processor.process(packet);
    require(!result.passed_through() && result.event == DpdfnetEvent::None,
            "valid packet stream failed open at callback " +
                std::to_string(index));
    require(result.inference_hops == result.processed_hops,
            "bypass skipped inference on a processed hop");
    if (result.disposition == DpdfnetDisposition::Processed) {
      require(result.frames && result.frames <= DPDFNET_MAX_REALTIME_PACKET_FRAMES,
              "drained output exceeded its realtime buffer");
      require(result.timestamp >= last_output_timestamp,
              "drained output timestamps moved backwards");
      last_output_timestamp = result.timestamp;
      require(result.frames <= timestamps.size(), "processor emitted excess audio");
      require(result.timestamp == timestamps.front(),
              "drained output changed its first sample timestamp");
      for (uint64_t i = 0; i < result.frames; ++i) {
        timestamps.pop_front();
        for (size_t channel = 0; channel < 2; ++channel) {
          require(result.data[channel][i] == expected[channel].front(),
                  "packet draining lost, duplicated, or reordered a bypass sample");
          expected[channel].pop_front();
        }
      }
      received += result.frames;
      ++outputs;
    }
  }
  const uint64_t startup = static_cast<uint64_t>(
      model->n_fft() + model->hop_size() * model->output_delay_hops());
  const uint64_t bound = (startup * rate + model->sample_rate() - 1) /
                         model->sample_rate() + prefill + 512;
  require(outputs > 30, "processor failed to drain the packet stream");
  require(sent - received <= bound, "packet size changes stranded buffered audio");
  require(processor.state().capacity_failures == 0,
          "valid packet stream exceeded the capacity plan");
  require(processor.state().timestamp_discontinuities == 0,
          "valid packet stream reset its timestamp history");
}

void test_variable_packets_and_bypass(const std::string &model_path) {
  const uint32_t sizes[] = {137, 441, 480, 512, 960, 1024};
  std::vector<uint32_t> stream;
  for (size_t i = 0; i < 80; ++i)
    stream.push_back(sizes[i % std::size(sizes)]);
  check_packet_drain(model_path, 48000, stream);
  check_packet_drain(model_path, 48000, stream, 10'000'000);
}

void test_packet_size_transitions(const std::string &model_path) {
  for (uint32_t rate : {48000, 44100, 96000}) {
    for (uint32_t large : {1024u, 2048u, DPDFNET_MAX_REALTIME_PACKET_FRAMES}) {
      std::vector<uint32_t> stream(16, 64);
      stream.insert(stream.end(), 48, large);
      stream.insert(stream.end(), 1024, 1);
      stream.insert(stream.end(), 48, large);
      stream.insert(stream.end(), 80, 137);
      check_packet_drain(model_path, rate, stream);
    }
  }
}

void test_jittered_packet_size_transitions(const std::string &model_path) {
  std::vector<uint32_t> stream(16, 256);
  stream.insert(stream.end(), 184, 1024);
  stream.insert(stream.end(), 128, 256);
  stream.insert(stream.end(), 184, 2048);
  stream.insert(stream.end(), 80, 137);
  for (uint32_t rate : {48000, 44100, 96000}) {
    const uint64_t jitter_ns = NS_PER_SECOND / rate;
    check_packet_drain(model_path, rate, stream, 0, jitter_ns);
    check_packet_drain(model_path, rate, stream, 10'000'000, jitter_ns);
    check_packet_drain(model_path, rate, stream, 3 * NS_PER_SECOND / rate,
                       jitter_ns);
  }
}

void test_packet_size_transitions_with_clock_jitter(
    const std::filesystem::path &fixtures) {
  const std::string model = (fixtures / "valid_delayed_identity.onnx").string();
  for (uint32_t rate : {48000, 44100, 96000}) {
    for (uint64_t jitter_ns : {2 * NS_PER_SECOND / rate, uint64_t{100'000}}) {
      for (uint32_t small : {64u, 256u}) {
        std::vector<uint32_t> stream(100, small);
        stream.insert(stream.end(), 100, small == 64 ? 2048u : 1024u);
        check_packet_drain(model, rate, stream, 0, jitter_ns);
      }
    }
  }
}

std::vector<float> process_signal(DpdfnetProcessor &processor,
                                  std::vector<float> &signal,
                                  uint64_t start_timestamp = NS_PER_SECOND) {
  const uint32_t sizes[] = {137, 441, 480, 512, 960, 1024};
  std::vector<float> output;
  output.reserve(signal.size());
  size_t offset = 0;
  size_t packet_index = 0;
  uint64_t timestamp = start_timestamp;
  std::vector<float> padding(1024, 0.0f);

  for (size_t guard = 0; output.size() < signal.size() && guard < 10000;
       ++guard) {
    const uint32_t requested = sizes[packet_index % std::size(sizes)];
    const uint32_t frames = offset < signal.size()
                                ? static_cast<uint32_t>(std::min<size_t>(
                                      requested, signal.size() - offset))
                                : requested;
    float *data =
        offset < signal.size() ? signal.data() + offset : padding.data();
    DpdfnetAudioPacket packet;
    packet.data[0] = data;
    packet.frames = frames;
    packet.timestamp = timestamp;
    const auto result = processor.process(packet);
    require(!result.passed_through(),
            "healthy processor unexpectedly passed through");
    if (result.disposition == DpdfnetDisposition::Processed)
      output.insert(output.end(), result.data[0],
                    result.data[0] + result.frames);

    if (offset < signal.size())
      offset += frames;
    timestamp += static_cast<uint64_t>(static_cast<double>(frames) / 48000.0 *
                                       NS_PER_SECOND);
    ++packet_index;
  }
  require(output.size() >= signal.size(), "processor failed to drain signal");
  output.resize(signal.size());
  return output;
}

// Returns the number of frames compared, so callers can require that the
// streams got past startup and real audio was checked.
size_t compare_results(const DpdfnetProcessResult &left,
                       const DpdfnetProcessResult &right) {
  require(left.disposition == right.disposition,
          "reset stream disposition differs from fresh stream");
  if (left.disposition != DpdfnetDisposition::Processed)
    return 0;
  require(left.frames == right.frames && left.timestamp == right.timestamp,
          "reset stream packet metadata differs from fresh stream");
  for (uint32_t frame = 0; frame < left.frames; ++frame) {
    require(nearly_equal(left.data[0][frame], right.data[0][frame], 2e-6f),
            "reset stream audio differs from fresh stream");
  }
  return left.frames;
}

void test_model_delay_alignment(const std::filesystem::path &fixtures) {
  for (uint32_t rate : {48000, 44100, 96000}) {
    for (int mode = 0; mode < 4; ++mode) {
      auto reference =
          make_processor((fixtures / "valid_identity.onnx").string(), rate);
      auto delayed = make_processor(
          (fixtures / "valid_delayed_identity.onnx").string(), rate);
      DpdfnetControls controls;
      controls.attenuation_limit_db = mode == 0 ? 0.0 : 24.0;
      controls.wet_mix = mode == 2 ? 0.5 : 1.0;
      controls.bypass = mode == 3;
      reference.set_controls(controls);
      delayed.set_controls(controls);

      const uint32_t frames = rate / 100;
      std::vector<float> input(frames);
      for (uint64_t epoch = 0; epoch < 2; ++epoch) {
        if (epoch && rate != 48000) {
          reference.replace_resamplers(
              prepare_dpdfnet_resamplers(rate, 48000, 480));
          delayed.replace_resamplers(
              prepare_dpdfnet_resamplers(rate, 48000, 480));
        }
        reference.reset_state();
        delayed.reset_state();
        std::vector<float> expected, actual;
        std::vector<uint64_t> expected_timestamps, actual_timestamps;
        for (uint64_t index = 0; index < 40; ++index) {
          for (size_t i = 0; i < frames; ++i)
            input[i] = static_cast<float>(
                0.1 * std::sin((index * frames + i) * 0.13 + epoch));
          DpdfnetAudioPacket packet;
          packet.data[0] = input.data();
          packet.frames = frames;
          packet.timestamp = (1 + epoch) * NS_PER_SECOND + index * 10'000'000;
          const auto collect = [&](DpdfnetProcessor &processor,
                                   std::vector<float> &samples,
                                   std::vector<uint64_t> &timestamps) {
            const auto result = processor.process(packet);
            require(!result.passed_through(), "delay alignment failed open");
            if (result.disposition == DpdfnetDisposition::Processed) {
              samples.insert(samples.end(), result.data[0],
                             result.data[0] + result.frames);
              timestamps.push_back(result.timestamp);
            }
          };
          collect(reference, expected, expected_timestamps);
          collect(delayed, actual, actual_timestamps);
        }
        require(actual.size() >= 30 * frames,
                "delayed model did not drain startup output");
        require(actual.size() <= expected.size(),
                "delayed model returned excess audio");
        require(std::equal(actual_timestamps.begin(), actual_timestamps.end(),
                           expected_timestamps.begin()),
                "model delay changed the output timeline");
        for (size_t i = 0; i < actual.size(); ++i)
          require(nearly_equal(actual[i], expected[i], 2e-6f),
                  "model delay misaligned audio: rate=" + std::to_string(rate) +
                      " mode=" + std::to_string(mode) + " epoch=" +
                      std::to_string(epoch) + " sample=" + std::to_string(i));
      }
    }
  }
}

void test_bundled_model_delay(const std::string &path) {
  DpdfnetModel model(path);
  require(model.output_delay_hops() == 4,
          "bundled model delay was not recognized");
  std::mt19937 rng(71921);
  std::uniform_real_distribution<float> sample(-0.3f, 0.3f);
  std::vector<std::pair<float, float>> history;
  for (int hop = 0; hop < 24; ++hop) {
    for (size_t i = 0; i < model.spectrum_size(); ++i)
      model.input_spectrum()[i] = sample(rng);
    history.emplace_back(model.input_spectrum()[800],
                         model.input_spectrum()[801]);
    model.enhance();
    if (hop < 8)
      continue;
    const double re = model.output_spectrum()[800];
    const double im = model.output_spectrum()[801];
    const double magnitude = std::hypot(re, im);
    require(magnitude > 1e-30, "bundled delay probe produced no signal");
    const auto [expected_re, expected_im] = history[hop - 4];
    const double expected_magnitude = std::hypot(expected_re, expected_im);
    require(std::hypot(re / magnitude - expected_re / expected_magnitude,
                       im / magnitude - expected_im / expected_magnitude) < 1e-5,
            "bundled model signal delay differs from its declared contract");
  }
}

void test_channel_and_timestamp_resets(const std::string &model_path) {
  DpdfnetProcessor transitioned = make_processor(model_path, 48000, 2);
  DpdfnetControls left;
  left.input_channel = 0;
  transitioned.set_controls(left);

  // Noise, so leftover model state would show in the output.
  std::mt19937 rng(7);
  std::normal_distribution<float> noise(0.0f, 0.05f);
  const auto noise_packet = [&] {
    std::vector<float> data(960);
    for (auto &value : data)
      value = noise(rng);
    return data;
  };
  std::vector<float> old_left = noise_packet();
  std::vector<float> old_right = noise_packet();
  DpdfnetAudioPacket old_packet;
  old_packet.data[0] = old_left.data();
  old_packet.data[1] = old_right.data();
  old_packet.frames = 960;
  for (size_t index = 0; index < 4; ++index) {
    old_packet.timestamp = 2 * NS_PER_SECOND + index * 20'000'000;
    transitioned.process(old_packet);
  }

  DpdfnetControls right = left;
  right.input_channel = 1;
  transitioned.set_controls(right);
  DpdfnetProcessor fresh = make_processor(model_path, 48000, 2);
  fresh.set_controls(right);

  std::vector<float> new_left = noise_packet();
  std::vector<float> new_right = noise_packet();
  size_t compared = 0;
  for (size_t packet_index = 0; packet_index < 6; ++packet_index) {
    DpdfnetAudioPacket packet;
    packet.data[0] = new_left.data();
    packet.data[1] = new_right.data();
    packet.frames = 960;
    packet.timestamp = 3 * NS_PER_SECOND + packet_index * 20'000'000;
    compared += compare_results(transitioned.process(packet),
                                fresh.process(packet));
  }
  require(compared >= 2 * 960, "channel change comparison saw no audio");

  std::vector<float> history = noise_packet();
  DpdfnetAudioPacket packet;
  packet.data[0] = history.data();
  packet.data[1] = history.data();
  packet.frames = 960;
  for (size_t index = 0; index < 4; ++index) {
    packet.timestamp = 4 * NS_PER_SECOND + index * 20'000'000;
    transitioned.process(packet);
  }

  DpdfnetProcessor backward_fresh = make_processor(model_path, 48000, 2);
  backward_fresh.set_controls(right);
  compared = 0;
  for (size_t index = 0; index < 6; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    compared += compare_results(transitioned.process(packet),
                                backward_fresh.process(packet));
  }
  require(compared >= 2 * 960, "backward jump comparison saw no audio");

  require(transitioned.state().timestamp_discontinuities == 2,
          "forward and backward timestamp jumps were not counted");

  // OBS smooths deviations under 70 ms, so the processor resets at 70 ms.
  DpdfnetProcessor forward_jump = make_processor(model_path, 48000, 2);
  forward_jump.set_controls(right);
  packet.timestamp = NS_PER_SECOND;
  forward_jump.process(packet);
  DpdfnetProcessor forward_fresh = make_processor(model_path, 48000, 2);
  forward_fresh.set_controls(right);
  constexpr uint64_t first_after_gap = NS_PER_SECOND + 20'000'000 + 70'000'000;
  compared = 0;
  for (size_t index = 0; index < 6; ++index) {
    packet.timestamp = first_after_gap + index * 20'000'000;
    const auto result = forward_jump.process(packet);
    require((result.event == DpdfnetEvent::TimestampDiscontinuity) ==
                (index == 0),
            "timestamp jump was not reported exactly once");
    compared += compare_results(result, forward_fresh.process(packet));
  }
  require(compared >= 2 * 960, "forward jump comparison saw no audio");
  packet.timestamp += 20'000'000 + 70'000'000;
  require(forward_jump.process(packet).event == DpdfnetEvent::None,
          "a later timestamp jump was reported again");
  require(forward_jump.state().timestamp_discontinuities == 2,
          "later timestamp jump was not counted");
  forward_jump.reset_state();
  require(forward_jump.state().timestamp_discontinuities == 0,
          "reset did not clear the timestamp jump count");

  DpdfnetProcessor tolerated = make_processor(model_path, 48000, 2);
  tolerated.set_controls(right);
  for (uint64_t index = 0; index < 8; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    tolerated.process(packet);
  }
  packet.timestamp = NS_PER_SECOND + 8 * 20'000'000 + 69'000'000;
  require(tolerated.process(packet).disposition ==
              DpdfnetDisposition::Processed,
          "timestamp deviation below the tolerance reset the stream");
  packet.timestamp = NS_PER_SECOND + 9 * 20'000'000;
  require(tolerated.process(packet).disposition ==
              DpdfnetDisposition::Processed,
          "timestamp deviation below the tolerance reset the stream");
  require(tolerated.state().timestamp_discontinuities == 0,
          "tolerated timestamp deviation was counted as a jump");
}

// A jump whose callback reports a failure is reported on the next callback
// instead of being lost.
// Mix all channels enhances the average of the inputs, for every output.
void test_mix_all_channels(const std::filesystem::path &fixtures) {
  const auto model = (fixtures / "valid_delayed_identity.onnx").string();
  DpdfnetProcessor mixed = make_processor(model, 48000, 2);
  DpdfnetControls controls;
  controls.input_channel = -1;
  mixed.set_controls(controls);
  DpdfnetProcessor mono = make_processor(model);

  std::mt19937 rng(7);
  std::normal_distribution<float> noise(0.0f, 0.05f);
  constexpr uint32_t frames = 480;
  std::vector<float> left(frames), right(frames), average(frames);
  size_t compared = 0;
  for (size_t index = 0; index < 20; ++index) {
    for (uint32_t i = 0; i < frames; ++i) {
      left[i] = noise(rng);
      right[i] = noise(rng);
      average[i] = (left[i] + right[i]) / 2.0f;
    }
    DpdfnetAudioPacket packet;
    packet.data[0] = left.data();
    packet.data[1] = right.data();
    packet.frames = frames;
    packet.timestamp = NS_PER_SECOND + index * 10'000'000;
    const auto result = mixed.process(packet);
    packet.data[0] = average.data();
    packet.data[1] = nullptr;
    compared += compare_results(result, mono.process(packet));
    require(std::equal(result.data[0], result.data[0] + result.frames,
                       result.data[1]),
            "the mixed voice differs between output channels");
  }
  require(compared >= 10 * frames, "channel mix comparison saw too little audio");
}

void test_discontinuity_survives_failure(const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.data[0] = silence.data();
  packet.frames = 960;
  for (uint64_t index = 0; index < 3; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    require(processor.process(packet).event == DpdfnetEvent::None,
            "silence failed before the jump");
  }
  packet.data[0] = tone.data();
  packet.timestamp = NS_PER_SECOND + 3 * 20'000'000 + 100'000'000;
  require(processor.process(packet).event == DpdfnetEvent::ProcessingFailure,
          "the jump's callback did not fail inference");
  packet.data[0] = silence.data();
  packet.timestamp += 20'000'000;
  const auto next = processor.process(packet);
  require(next.event == DpdfnetEvent::TimestampDiscontinuity &&
              std::string(next.message.data()).find("moved 100.0 ms") !=
                  std::string::npos,
          "a jump in a failing callback was not reported afterwards");
}

void test_empty_resampler_replacement_is_noop(const std::string &model_path) {
  DpdfnetProcessor control = make_processor(model_path);
  DpdfnetProcessor unchanged = make_processor(model_path);
  std::vector<float> data(960, 0.04f);
  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = 960;
  packet.timestamp = NS_PER_SECOND;
  size_t compared = 0;
  for (size_t index = 0; index < 8; ++index) {
    // Mid-stream, after output has started.
    if (index == 4)
      unchanged.replace_resamplers({});
    compared += compare_results(control.process(packet),
                                unchanged.process(packet));
    packet.timestamp += 20'000'000;
  }
  require(compared >= 4 * 960,
          "empty resampler replacement comparison saw no audio");
}

void test_extreme_contract_capacity_plan() {
  const auto low_rate = plan_dpdfnet_realtime_capacity(8000, 8192);
  const size_t native_window = 8192 * (384000 / 8000);
  require(low_rate.output_samples >=
              native_window + DPDFNET_MAX_REALTIME_PACKET_FRAMES,
          "8 kHz / 8192 FFT plan cannot hold the native-rate output window");
  require(low_rate.dry_samples > low_rate.output_samples,
          "extreme contract plan cannot retain latency-aligned dry audio");
  require(low_rate.packet_infos >= native_window,
          "extreme contract plan cannot queue small native packets");

  const auto high_rate = plan_dpdfnet_realtime_capacity(384000, 8192);
  const size_t model_input =
      DPDFNET_MAX_REALTIME_PACKET_FRAMES * (384000 / 8000);
  require(high_rate.input_samples >= model_input + 8192,
          "384 kHz model plan cannot hold an upsampled 8 kHz packet");
}

void test_extreme_contract_stream(const std::filesystem::path &fixtures) {
  // An identity model at 8 kHz with an 8192-point frame: the largest
  // window the capacity plan allows, resampled from 48 kHz.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "valid_extreme_capacity.onnx").string(), 48000);

  std::vector<float> data(960, 0.025f);
  uint64_t timestamp = NS_PER_SECOND;
  size_t processed = 0;
  for (size_t packet_index = 0; packet_index < 160; ++packet_index) {
    DpdfnetAudioPacket packet;
    packet.data[0] = data.data();
    packet.frames = static_cast<uint32_t>(data.size());
    packet.timestamp = timestamp;
    const auto result = processor.process(packet);
    require(!result.passed_through(),
            "extreme contract stream reset at its former fixed capacity");
    if (result.disposition == DpdfnetDisposition::Processed) {
      // The first output frame overlaps the zero history before the input.
      for (uint32_t frame = 0; frame < result.frames; ++frame, ++processed) {
        require(processed < 8192 * 6 ||
                    nearly_equal(result.data[0][frame], 0.025f, 1e-4f),
                "extreme contract stream changed the input level");
      }
    }
    timestamp += 20'000'000;
  }
  require(processed > 60 * data.size(),
          "extreme contract stream never reached processed output");
}

void test_capacity_failure_diagnostics(const std::string &model_path) {
  std::vector<float> oversized(DPDFNET_MAX_REALTIME_PACKET_FRAMES + 1, 0.02f);
  DpdfnetAudioPacket packet;
  packet.data[0] = oversized.data();
  packet.frames = static_cast<uint32_t>(oversized.size());
  packet.timestamp = NS_PER_SECOND;

  DpdfnetProcessor native = make_processor(model_path);
  auto result = native.process(packet);
  require(result.disposition == DpdfnetDisposition::Passthrough &&
              result.event == DpdfnetEvent::OversizedPacket,
          "first oversized packet was not reported while failing open");
  auto state = native.state();
  require(state.oversized_packets == 1 && state.capacity_failures == 0 &&
              state.capacity_recovery_pending && !state.processing_disabled &&
              !state.consecutive_failures,
          "oversized packet changed the wrong processor state");

  packet.timestamp += 200'000'000;
  result = native.process(packet);
  require(result.event == DpdfnetEvent::None &&
              native.state().oversized_packets == 2,
          "repeated oversized packet was not counted or was reported twice");

  std::vector<float> supported(960, 0.02f);
  packet.data[0] = supported.data();
  packet.frames = static_cast<uint32_t>(supported.size());
  packet.timestamp += 200'000'000;
  result = native.process(packet);
  require(!result.passed_through() && !native.state().capacity_recovery_pending,
          "supported packet did not recover the native pipeline");

  native.reset_state();
  state = native.state();
  require(state.oversized_packets == 0 && state.capacity_failures == 0,
          "Reset did not clear capacity diagnostics");
  packet.data[0] = oversized.data();
  packet.frames = static_cast<uint32_t>(oversized.size());
  packet.timestamp += 200'000'000;
  require(native.process(packet).event == DpdfnetEvent::OversizedPacket,
          "Reset did not rearm oversized-packet reporting");

  constexpr uint32_t resampled_rate = 44100;
  DpdfnetProcessor resampled = make_processor(model_path, resampled_rate);
  std::vector<float> resampled_audio(882, 0.02f);
  packet.data[0] = resampled_audio.data();
  packet.frames = static_cast<uint32_t>(resampled_audio.size());
  packet.timestamp = 2 * NS_PER_SECOND;
  (void)resampled.process(packet);

  packet.data[0] = oversized.data();
  packet.frames = static_cast<uint32_t>(oversized.size());
  packet.timestamp += 200'000'000;
  result = resampled.process(packet);
  require(result.event == DpdfnetEvent::OversizedPacket &&
              result.resampler_refresh_needed &&
              resampled.state().resampler_refresh_required,
          "resampled oversized packet did not invalidate stale resamplers");

  packet.timestamp += 200'000'000;
  result = resampled.process(packet);
  require(!result.resampler_refresh_needed &&
              resampled.state().oversized_packets == 2,
          "continuous oversized packets repeatedly requested resamplers");

  state = resampled.state();
  resampled.replace_resamplers(prepare_dpdfnet_resamplers(
      resampled_rate, state.model_rate, state.hop_size));
  packet.timestamp += 200'000'000;
  result = resampled.process(packet);
  require(!result.resampler_refresh_needed && resampled.state().resampling,
          "unused fresh resamplers were invalidated by another oversized "
          "packet");

  packet.data[0] = resampled_audio.data();
  packet.frames = static_cast<uint32_t>(resampled_audio.size());
  packet.timestamp += 200'000'000;
  result = resampled.process(packet);
  require(!result.passed_through() &&
              !resampled.state().capacity_recovery_pending,
          "supported packet did not recover the resampled pipeline");

  packet.data[0] = oversized.data();
  packet.frames = static_cast<uint32_t>(oversized.size());
  packet.timestamp += 200'000'000;
  result = resampled.process(packet);
  require(result.resampler_refresh_needed &&
              resampled.state().resampler_refresh_required,
          "later oversized packet did not invalidate used resamplers");
}

void test_nonfinite_input(const std::filesystem::path &fixtures) {
  // This model fails on any nonzero input. The other channel checks that
  // bypass preserves the finite samples surrounding each invalid value.
  auto processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string(), 48000, 2);
  DpdfnetControls controls;
  controls.bypass = true;
  processor.set_controls(controls);
  std::array<float, 960> left{}, right{};
  right.fill(0.25f);
  left[5] = right[5] = std::numeric_limits<float>::quiet_NaN();
  left[6] = right[6] = std::numeric_limits<float>::infinity();
  left[7] = right[7] = -std::numeric_limits<float>::infinity();
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  packet.timestamp = NS_PER_SECOND;
  packet.data[0] = left.data();
  packet.data[1] = right.data();
  const auto result = processor.process(packet);
  require(result.disposition == DpdfnetDisposition::Processed &&
              result.event == DpdfnetEvent::None && result.frames == 480,
          "invalid input interrupted processing");
  for (size_t i = 0; i < result.frames; ++i)
    require(result.data[0][i] == 0.0f &&
                result.data[1][i] == (i >= 5 && i <= 7 ? 0.0f : 0.25f),
            "invalid input leaked or changed a neighboring sample");
}

// The right channel carries sample indices through the failure and restart.
// Bypass keeps inference running and makes every original sample observable.
void test_failure_timeline(const std::string &model_path, uint32_t rate,
                           bool oversized) {
  auto processor = make_processor(model_path, rate, 2);
  DpdfnetControls controls;
  controls.bypass = true;
  processor.set_controls(controls);
  const auto marker = [](int64_t frame) {
    return frame < 0 ? 0.0f : static_cast<float>(frame % 997 + 1) / 4096;
  };
  int64_t sent = 0, next = 0;
  bool started = false;
  int refresh_at = -1;
  const auto refresh = [&] {
    if (rate != 48000)
      processor.replace_resamplers(
          prepare_dpdfnet_resamplers(rate, 48000, 480));
  };
  for (int n = 0; n < 80; ++n) {
    // A failed rebuild may clear the invalid pair before the next attempt.
    if (n == 22 && rate != 48000)
      processor.replace_resamplers({});
    if (n == refresh_at)
      refresh();
    // Fail immediately after a reset and delay the worker while tiny
    // packets pass through the saved tail.
    if (oversized && n == 38) {
      processor.reset_state();
      refresh();
    }
    const bool large = oversized && (n == 0 || n == 20 || n == 21 || n == 38);
    DpdfnetAudioPacket packet;
    packet.frames =
        large ? 2 * DPDFNET_MAX_REALTIME_PACKET_FRAMES + 137 : rate / 100;
    if (oversized && n > 38 && n < 52)
      packet.frames = 1;
    packet.timestamp = NS_PER_SECOND + sent * NS_PER_SECOND / rate;
    std::vector<float> left(packet.frames), right(packet.frames);
    for (uint32_t i = 0; i < packet.frames; ++i) {
      left[i] = oversized ? marker(sent + i) : 0.0f;
      right[i] = -marker(sent + i);
    }
    if (!oversized && n == 20)
      left[30] = 0.1f; // The faulty model fails only on nonzero input.
    packet.data[0] = left.data();
    packet.data[1] = right.data();
    sent += packet.frames;
    const auto result = processor.process(packet);
    if (n == (oversized ? 0 : 20))
      require(result.event == (oversized ? DpdfnetEvent::OversizedPacket
                                         : DpdfnetEvent::ProcessingFailure),
              "test did not trigger the intended fault");
    if (n == 20)
      require(result.disposition == DpdfnetDisposition::DelayedPassthrough,
              "failure did not preserve the queued audio");
    if (result.resampler_refresh_needed)
      refresh_at = n == 38 ? 52 : n + 4;
    if (result.disposition == DpdfnetDisposition::Pending)
      continue;
    const bool direct = result.disposition == DpdfnetDisposition::Passthrough;
    const uint64_t stamp = direct ? packet.timestamp : result.timestamp;
    const int64_t first = std::llround(
        (static_cast<int64_t>(stamp) - static_cast<int64_t>(NS_PER_SECOND)) *
        (rate / 1e9));
    require(!started || first == next,
            "failure skipped or repeated audio at packet " + std::to_string(n) +
                " by " + std::to_string(first - next) + " frames");
    started = true;
    const auto frames = direct ? packet.frames : result.frames;
    const float *samples = direct ? right.data() : result.data[1];
    for (uint32_t i = 0; i < frames; ++i)
      require(samples[i] == -marker(first + i),
              "failure changed or reordered dry audio");
    next = first + frames;
  }
  require(started && sent - next < rate / 10 &&
              !processor.state().capacity_failures &&
              !processor.state().resampler_refresh_required &&
              !processor.state().processing_disabled &&
              (rate == 48000 || processor.state().resampling),
          "failed stream never caught up");
}

// After a fault the queue can contain both original audio already due to
// play and newer input that should go silent on a cold change.
void test_change_during_recovery(const std::filesystem::path &fixtures) {
  for (int change = 0; change < 3; ++change) {
    auto processor = make_processor(
        (fixtures / "valid_delayed_identity.onnx").string(), 48000, 2);
    constexpr uint32_t large = DPDFNET_MAX_REALTIME_PACKET_FRAMES + 1;
    std::vector<float> left(large, 0.125f), right(large, -0.25f);
    DpdfnetAudioPacket packet;
    packet.data[0] = left.data();
    packet.data[1] = right.data();
    packet.timestamp = NS_PER_SECOND;
    const auto feed = [&](uint32_t frames) {
      packet.frames = frames;
      const auto result = processor.process(packet);
      packet.timestamp += frames * NS_PER_SECOND / 48000;
      return result;
    };
    for (int i = 0; i < 10; ++i)
      feed(480);
    require(feed(large).event == DpdfnetEvent::OversizedPacket,
            "oversized packet did not start recovery");
    // Let 20 ms of the 50 ms original audio play before the change.
    feed(480);
    feed(480);
    if (change == 0) {
      processor.reset_state();
    } else if (change == 1) {
      DpdfnetControls controls;
      controls.input_channel = 1;
      processor.set_controls(controls);
    } else {
      processor.replace_model(
          prepare_dpdfnet_model((fixtures / "valid_identity.onnx").string()));
    }
    size_t checked = 0;
    for (int i = 0; i < 5 && checked < 2400; ++i) {
      const auto result = feed(480);
      for (uint32_t j = 0; j < result.frames && checked < 2400;
           ++j, ++checked) {
        const bool original = checked < 1440;
        require(result.data[0][j] == (original ? 0.125f : 0.0f) &&
                    result.data[1][j] == (original ? -0.25f : 0.0f),
                "change silenced queued passthrough or leaked later input");
      }
    }
    require(checked == 2400, "change failed to drain the saved audio");
  }
}

// Mix an identity model into both channels. The silent right input makes
// the processed half observable even if the original audio is correct.
void test_wet_recovery(const std::filesystem::path &fixtures, uint32_t rate) {
  auto processor = make_processor(
      (fixtures / "valid_delayed_identity.onnx").string(), rate, 2);
  DpdfnetControls controls;
  controls.wet_mix = 0.5;
  processor.set_controls(controls);
  const auto signal = [rate](uint64_t frame) {
    const double t = static_cast<double>(frame) / rate;
    return static_cast<float>(0.2 * std::sin(2 * kPi * 997 * t) +
                              0.1 * std::sin(2 * kPi * 2731 * t));
  };
  uint64_t sent = 0, restart = 0;
  size_t checked = 0;
  for (int n = 0; n < 40; ++n) {
    if (n == 13 && rate != 48000)
      processor.replace_resamplers(
          prepare_dpdfnet_resamplers(rate, 48000, 480));
    if (n == (rate == 48000 ? 11 : 13))
      restart = sent;
    DpdfnetAudioPacket packet;
    packet.frames =
        n == 10 ? DPDFNET_MAX_REALTIME_PACKET_FRAMES + 1 : rate / 100;
    packet.timestamp = NS_PER_SECOND + sent * NS_PER_SECOND / rate;
    std::vector<float> left(packet.frames), right(packet.frames);
    for (uint32_t i = 0; i < packet.frames; ++i)
      left[i] = signal(sent + i);
    packet.data[0] = left.data();
    packet.data[1] = right.data();
    sent += packet.frames;
    const auto result = processor.process(packet);
    if (n == 10)
      require(result.event == DpdfnetEvent::OversizedPacket &&
                  result.resampler_refresh_needed == (rate != 48000),
              "oversized packet did not trigger the expected recovery");
    if (!restart || !result.frames)
      continue;
    const uint64_t first =
        std::llround((result.timestamp - NS_PER_SECOND) * (rate / 1e9));
    // Allow the STFT and resamplers to settle.
    for (uint32_t i = 0; i < result.frames; ++i) {
      const uint64_t frame = first + i;
      if (frame < restart + rate / 50)
        continue;
      const float expected = signal(frame);
      require(nearly_equal(result.data[0][i], expected, 1e-3f) &&
                  nearly_equal(result.data[1][i], 0.5f * expected, 1e-3f),
              "recovered mix is out of sync at " + std::to_string(rate) + " Hz");
      ++checked;
    }
  }
  require(checked >= rate / 10, "too little processed audio after recovery");
}

void test_capacity_invariant_diagnostic(const std::string &model_path) {
  DpdfnetProcessor processor;
  processor.set_format(48000, 1);
  auto model = prepare_dpdfnet_model(model_path);
  model.realtime = DpdfnetRealtimeStorage{};
  processor.replace_model(std::move(model));

  std::vector<float> data(480, 0.02f);
  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = static_cast<uint32_t>(data.size());
  packet.timestamp = NS_PER_SECOND;
  auto result = processor.process(packet);
  require(result.disposition == DpdfnetDisposition::Passthrough &&
              result.event == DpdfnetEvent::CapacityInvariantFailure,
          "unexpected buffer exhaustion was not reported while failing open");
  auto state = processor.state();
  require(state.capacity_failures == 1 && state.oversized_packets == 0 &&
              state.capacity_recovery_pending && !state.processing_disabled &&
              !state.consecutive_failures,
          "capacity invariant failure changed the wrong processor state");

  packet.timestamp += 10'000'000;
  result = processor.process(packet);
  require(result.event == DpdfnetEvent::None &&
              processor.state().capacity_failures == 2,
          "repeated capacity invariant failure was not counted or was reported "
          "twice");
}

void test_realtime_overload_disable(const std::string &model_path) {
  DpdfnetProcessor processor = make_processor(model_path);
  require(processor.disable_for_realtime_overload(
              "processing used 20000 us for 10000 us of model audio"),
          "realtime overload did not open the circuit");
  auto snapshot = processor.snapshot();
  require(snapshot.processing_disabled &&
              snapshot.disable_reason == DpdfnetDisableReason::RealtimeOverload,
          "realtime overload circuit did not retain its distinct reason");
  require(snapshot.consecutive_failures == 0 &&
              snapshot.last_error.find("20000 us") != std::string::npos,
          "realtime overload was misreported as a processing failure");

  std::vector<float> data(960, 0.02f);
  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = static_cast<uint32_t>(data.size());
  packet.timestamp = NS_PER_SECOND;
  require(processor.process(packet).disposition !=
              DpdfnetDisposition::Passthrough,
          "overload pause dropped out of the delay-matched pipeline");

  processor.reset_state();
  snapshot = processor.snapshot();
  require(!snapshot.processing_disabled &&
              snapshot.disable_reason == DpdfnetDisableReason::None,
          "Reset did not close the realtime overload circuit");
  packet.timestamp += 20'000'000;
  require(processor.process(packet).disposition !=
              DpdfnetDisposition::Passthrough,
          "Reset did not resume processing after realtime overload");

  require(!processor.resume_after_overload(),
          "resume acted without an overload pause");
  require(processor.disable_for_realtime_overload("second overload") &&
              processor.resume_after_overload(),
          "resume did not close the realtime overload circuit");
  snapshot = processor.snapshot();
  require(!snapshot.processing_disabled && snapshot.last_error.empty(),
          "resume left the overload state behind");
}

// With a delayed-identity model, enhanced and paused output are the same
// signal, so a stream that pauses and resumes must match one that never
// paused: no dropped, repeated, or shifted samples at either transition.
void test_overload_pause_continuity(const std::filesystem::path &fixtures) {
  const std::string model = (fixtures / "valid_delayed_identity.onnx").string();
  for (uint32_t rate : {48000, 44100, 96000}) {
    auto reference = make_processor(model, rate);
    auto paused = make_processor(model, rate);
    const uint32_t frames = rate / 100;
    std::vector<float> input(frames);
    std::vector<float> expected, actual;
    std::vector<uint64_t> expected_timestamps, actual_timestamps;
    for (uint64_t index = 0; index < 60; ++index) {
      if (index == 15)
        require(paused.disable_for_realtime_overload("test overload"),
                "overload pause did not open");
      if (index == 35)
        require(paused.resume_after_overload(), "overload pause did not close");
      for (size_t i = 0; i < frames; ++i)
        input[i] =
            static_cast<float>(0.1 * std::sin((index * frames + i) * 0.13));
      DpdfnetAudioPacket packet;
      packet.data[0] = input.data();
      packet.frames = frames;
      packet.timestamp = NS_PER_SECOND + index * 10'000'000;
      const auto collect = [&](DpdfnetProcessor &processor,
                               std::vector<float> &samples,
                               std::vector<uint64_t> &timestamps) {
        const auto result = processor.process(packet);
        require(!result.passed_through() && result.event == DpdfnetEvent::None,
                "overload pause left the delay-matched pipeline");
        if (result.disposition == DpdfnetDisposition::Processed) {
          samples.insert(samples.end(), result.data[0],
                         result.data[0] + result.frames);
          timestamps.push_back(result.timestamp);
        }
      };
      collect(reference, expected, expected_timestamps);
      collect(paused, actual, actual_timestamps);
    }
    require(actual.size() == expected.size() &&
                actual_timestamps == expected_timestamps,
            "overload pause changed the output timeline at " +
                std::to_string(rate) + " Hz");
    for (size_t i = 0; i < actual.size(); ++i)
      require(nearly_equal(actual[i], expected[i], 2e-6f),
              "overload pause changed the audio at " + std::to_string(rate) +
                  " Hz, sample " + std::to_string(i));
  }
}

struct FadeRun {
  std::vector<float> output;
  // Model inferences per input packet.
  std::vector<size_t> inference;
};

// Feeds 480-frame packets, pausing and resuming before the given packets. The
// stream must stay delay-matched: Pending only during startup, then one
// contiguous, finite 480-frame packet out per packet in, so a test cannot
// pass on audio from before the transition it checks.
FadeRun run_fade(DpdfnetProcessor &processor, std::vector<float> &input,
                 uint64_t pause_at, uint64_t resume_at) {
  FadeRun run;
  bool started = false;
  size_t startup = 0;
  uint64_t next_timestamp = 0;
  for (uint64_t index = 0; index * 480 < input.size(); ++index) {
    if (index == pause_at)
      require(processor.disable_for_realtime_overload("test overload"),
              "overload pause did not open");
    if (index == resume_at)
      require(processor.resume_after_overload(),
              "overload pause did not close");
    DpdfnetAudioPacket packet;
    packet.data[0] = input.data() + index * 480;
    packet.frames = 480;
    packet.timestamp = NS_PER_SECOND + index * 10'000'000;
    const auto result = processor.process(packet);
    const std::string at = " at packet " + std::to_string(index);
    require(!result.passed_through() && result.event == DpdfnetEvent::None,
            "fade test left the delay-matched pipeline" + at);
    run.inference.push_back(result.inference_hops);
    if (result.disposition == DpdfnetDisposition::Pending) {
      require(!started, "fade test stopped receiving audio" + at);
      ++startup;
      continue;
    }
    require(result.frames == 480 &&
                (!started || result.timestamp == next_timestamp),
            "fade test broke the output timeline" + at);
    started = true;
    next_timestamp = result.timestamp + 10'000'000;
    for (uint32_t frame = 0; frame < result.frames; ++frame)
      require(std::isfinite(result.data[0][frame]),
              "fade test produced non-finite audio" + at);
    run.output.insert(run.output.end(), result.data[0],
                      result.data[0] + result.frames);
  }
  require(started && startup <= 6, "fade test startup took too long");
  return run;
}

// Heard-to-input level ratio per 10 ms block for noise at a 50 dB limit,
// with an overload pause and resume at the given packets.
std::vector<double> fade_trace(const std::filesystem::path &model, double wet,
                               uint64_t pause_at, uint64_t resume_at,
                               uint64_t packets) {
  auto processor = make_processor(model.string());
  DpdfnetControls controls;
  controls.attenuation_limit_db = 50.0;
  controls.wet_mix = wet;
  processor.set_controls(controls);
  std::mt19937 rng(11);
  std::normal_distribution<float> noise(0.0f, 0.05f);
  std::vector<float> input(packets * 480);
  for (float &sample : input)
    sample = noise(rng);
  const auto output = run_fade(processor, input, pause_at, resume_at).output;
  std::vector<double> ratio;
  for (size_t block = 0; (block + 1) * 480 <= output.size(); ++block) {
    double in = 0.0;
    double out = 0.0;
    for (size_t i = block * 480; i < (block + 1) * 480; ++i) {
      in += static_cast<double>(input[i]) * input[i];
      out += static_cast<double>(output[i]) * output[i];
    }
    ratio.push_back(10.0 * std::log10(out / in + 1e-30));
  }
  return ratio;
}

// A pause and a resume must fade the noise floor instead of switching it. At a
// 50 dB limit, switching in one hop steps the level by about 45 dB, which
// sounds like a click. The pause fades about 5 dB per 10 ms.
void test_overload_pause_fades(const std::string &model_path) {
  auto processor = make_processor(model_path);
  DpdfnetControls controls;
  controls.attenuation_limit_db = 50.0;
  processor.set_controls(controls);
  std::mt19937 rng(7);
  std::normal_distribution<float> noise(0.0f, 0.01f);
  std::vector<float> input(900 * 480);
  for (float &sample : input)
    sample = noise(rng);
  const auto output = run_fade(processor, input, 300, 600).output;
  std::vector<double> levels;
  for (size_t block = 0; (block + 1) * 480 <= output.size(); ++block) {
    double energy = 0.0;
    for (size_t i = block * 480; i < (block + 1) * 480; ++i)
      energy += static_cast<double>(output[i]) * output[i];
    levels.push_back(10.0 * std::log10(energy / 480.0 + 1e-20));
  }
  const double input_db = 20.0 * std::log10(0.01);
  const auto level_at = [&](double seconds) {
    return levels[static_cast<size_t>(seconds * 100.0)];
  };
  require(level_at(2.5) < input_db - 30.0 && level_at(3.5) > input_db - 3.0 &&
              level_at(6.5) < input_db - 30.0,
          "fade test did not pause and resume suppression");
  for (size_t block = 250; block + 1 < 700; ++block) {
    require(std::fabs(levels[block + 1] - levels[block]) < 8.0,
            "overload pause or resume stepped the noise floor by " +
                std::to_string(levels[block + 1] - levels[block]) + " dB at " +
                std::to_string(block / 100.0) + " s");
  }
}

size_t first_block(const std::vector<double> &ratio, size_t from, bool above,
                   double level) {
  for (size_t block = from; block < ratio.size(); ++block) {
    if (above ? ratio[block] > level : ratio[block] < level)
      return block;
  }
  throw TestFailure("fade never crossed " + std::to_string(level) + " dB");
}

// A pause must raise the level from -50 dB to 0 dB over 100 ms in steps of
// about 5 dB, and a resume lower it back over 200 ms in steps of about
// 2.5 dB, starting output_delay_hops later because the model restarts.
void check_fade_envelope(const std::vector<double> &ratio, const char *name) {
  const std::string label = std::string(name) + ": ";
  for (size_t block = 50; block < 90; ++block)
    require(std::fabs(ratio[block] + 50.0) < 0.5,
            label + "steady suppression is not the 50 dB limit");
  const size_t pause_start = first_block(ratio, 90, true, -49.5);
  const size_t pause_end = first_block(ratio, pause_start, true, -0.5);
  const size_t resume_start = first_block(ratio, pause_end + 2, false, -0.5);
  const size_t resume_end = first_block(ratio, resume_start, false, -49.5);
  require(pause_end - pause_start >= 9 && pause_end - pause_start <= 11,
          label + "pause fade did not last 100 ms");
  require(resume_end - resume_start >= 19 && resume_end - resume_start <= 21,
          label + "resume fade did not last 200 ms");
  const int pause_lag = static_cast<int>(pause_start) - 100;
  const int resume_lag = static_cast<int>(resume_start) - 200;
  require(resume_lag - pause_lag == 4,
          label + "resume did not bridge output_delay_hops before fading: " +
              "pause lag " + std::to_string(pause_lag) + ", resume lag " +
              std::to_string(resume_lag));
  for (size_t block = pause_end; block < resume_start; ++block)
    require(std::fabs(ratio[block]) < 0.5,
            label + "paused audio is not the unsuppressed input");
  for (size_t block = 90; block + 1 < ratio.size(); ++block) {
    const double step = ratio[block + 1] - ratio[block];
    require(std::fabs(step) < 6.0, label + "level stepped by " +
                                       std::to_string(step) + " dB at block " +
                                       std::to_string(block));
    // Levels only rise until the resume fade begins, then only fall.
    require(block + 1 < resume_start ? step > -0.5 : step < 0.5,
            label + "fade reversed direction at block " +
                std::to_string(block));
  }
}

void test_overload_fade_envelope(const std::filesystem::path &fixtures) {
  check_fade_envelope(
      fade_trace(fixtures / "valid_delayed_silence.onnx", 1.0, 100, 200, 300),
      "silence model");
  // Enhanced output is the inverted input, so a 50% mix cancels to the limit.
  // Fading anything but the whole mix would unmask the full level at once.
  check_fade_envelope(
      fade_trace(fixtures / "valid_delayed_negation.onnx", 0.5, 100, 200, 300),
      "phase-inverting model at 50% mix");
}

// A retry can land before a pause has faded out, for example when callbacks
// stall. The model is still running, so the fade must turn around without a
// jump or a bridge.
void test_overload_fade_interrupted(const std::filesystem::path &fixtures) {
  for (const char *name :
       {"valid_delayed_silence.onnx", "valid_delayed_negation.onnx"}) {
    const double wet =
        std::string(name).find("negation") != std::string::npos ? 0.5 : 1.0;
    const auto ratio = fade_trace(fixtures / name, wet, 100, 105, 200);
    double peak = -100.0;
    for (size_t block = 90; block + 1 < ratio.size(); ++block) {
      peak = std::max(peak, ratio[block]);
      require(std::fabs(ratio[block + 1] - ratio[block]) < 6.0,
              std::string(name) + ": interrupted fade stepped by " +
                  std::to_string(ratio[block + 1] - ratio[block]) + " dB");
    }
    require(peak > -35.0 && peak < -15.0,
            std::string(name) + ": interrupted fade did not turn around");
    require(std::fabs(ratio.back() + 50.0) < 0.5,
            std::string(name) +
                ": interrupted fade did not return to the limit");
  }
}

// Inference during a pause runs from the first packet after it.
size_t inference_after(const FadeRun &run, size_t from) {
  size_t total = 0;
  for (size_t index = from; index < run.inference.size(); ++index)
    total += run.inference[index];
  return total;
}

// A pause fades out only enhanced audio that has been heard. Before the first
// processed hop goes out there is none, whether startup output is still
// discarded or the delay line has just filled, so the model stops at once.
void test_overload_pause_during_startup(const std::filesystem::path &fixtures) {
  std::mt19937 rng(11);
  std::normal_distribution<float> noise(0.0f, 0.05f);
  std::vector<float> input(100 * 480);
  for (float &sample : input)
    sample = noise(rng);
  // The four-hop delay model's first processed hop goes out at packet 5.
  for (uint64_t pause_at = 0; pause_at <= 6; ++pause_at) {
    auto processor =
        make_processor((fixtures / "valid_delayed_silence.onnx").string());
    const auto run = run_fade(processor, input, pause_at, 1000);
    const size_t expected = pause_at <= 5 ? 0 : 9;
    require(inference_after(run, pause_at) == expected,
            "pause before packet " + std::to_string(pause_at) +
                " ran the model " +
                std::to_string(inference_after(run, pause_at)) + " times");
  }
  // With nothing to fade, output is the delayed input once the first hop has
  // faded in through overlap-add.
  auto processor =
      make_processor((fixtures / "valid_delayed_silence.onnx").string());
  const auto run = run_fade(processor, input, 0, 1000);
  for (size_t i = 2 * 480; i < run.output.size(); ++i)
    require(nearly_equal(run.output[i], input[i], 1e-5f),
            "pause during startup did not pass the input through");
}

// A pause runs the model only while its output can still be heard, then stops
// it, and a resume from a full pause restarts it on every hop.
void test_overload_fade_out_inference(const std::filesystem::path &fixtures) {
  std::vector<float> input(200 * 480, 0.01f);
  struct Setting {
    const char *name;
    bool bypass;
    double wet_mix;
    double limit_db;
    size_t fade_out_inferences;
  };
  for (const Setting &setting : {Setting{"heard", false, 1.0, 50.0, 9},
                                 Setting{"Bypass", true, 1.0, 50.0, 0},
                                 Setting{"0% mix", false, 0.0, 50.0, 0},
                                 Setting{"0 dB limit", false, 1.0, 0.0, 0}}) {
    auto processor =
        make_processor((fixtures / "valid_delayed_silence.onnx").string());
    DpdfnetControls controls;
    controls.bypass = setting.bypass;
    controls.wet_mix = setting.wet_mix;
    controls.attenuation_limit_db = setting.limit_db;
    processor.set_controls(controls);
    const auto run = run_fade(processor, input, 100, 150);
    size_t paused = 0;
    for (size_t index = 100; index < 150; ++index)
      paused += run.inference[index];
    require(paused == setting.fade_out_inferences,
            std::string(setting.name) + ": fade-out ran the model " +
                std::to_string(paused) + " times");
    for (size_t index = 150; index < 200; ++index)
      require(run.inference[index] == 1,
              std::string(setting.name) +
                  ": resume did not run the model on every hop");
  }
}

// A callback that fails still reports the inference it spent, whether it was
// processing normally or fading out a pause.
void test_failure_reports_inference(const std::filesystem::path &fixtures) {
  const auto model =
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string();
  std::vector<float> silence(960, 0.0f);
  std::vector<float> data(960, 0.1f);
  for (bool paused : {false, true}) {
    auto processor = make_processor(model);
    DpdfnetAudioPacket packet;
    packet.frames = static_cast<uint32_t>(data.size());
    // The model stays finite on silence, so the stream reaches steady output.
    for (uint64_t index = 0; index < 4; ++index) {
      packet.data[0] = silence.data();
      packet.timestamp = NS_PER_SECOND + index * 20'000'000;
      require(processor.process(packet).event == DpdfnetEvent::None,
              "silent warm-up failed");
    }
    if (paused)
      require(processor.disable_for_realtime_overload("test overload"),
              "overload pause did not open");
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + 4 * 20'000'000;
    const auto result = processor.process(packet);
    require(result.event == DpdfnetEvent::ProcessingFailure &&
                result.inference_hops == 1,
            std::string(paused ? "paused" : "normal") +
                " failure did not report its inference");
  }
}

std::vector<float> tone(size_t packets, float peak) {
  std::vector<float> signal(packets * 480);
  for (size_t i = 0; i < signal.size(); ++i)
    signal[i] =
        peak * static_cast<float>(std::sin(2.0 * kPi * 1000.0 * i / 48000.0));
  return signal;
}

// A fade must not amplify: a quiet stretch right before a pause once made a
// held output-to-input ratio push a tone far past full scale.
void test_overload_fade_gain_bound(const std::string &model_path) {
  auto processor = make_processor(model_path);
  DpdfnetControls controls;
  controls.attenuation_limit_db = 50.0;
  processor.set_controls(controls);
  auto input = tone(160, 0.1f);
  for (size_t i = 94 * 480; i < 100 * 480; ++i)
    input[i] *= 0.1f;
  const auto output = run_fade(processor, input, 100, 1000).output;
  float peak = 0.0f;
  for (float sample : output)
    peak = std::max(peak, std::fabs(sample));
  require(peak < 0.15f,
          "overload fade amplified audio to a peak of " + std::to_string(peak));
}

// Model output on silent input must fade like any other: it once stayed
// silent until the last resume hop and then appeared at full level.
void test_overload_fade_model_residual(const std::filesystem::path &fixtures) {
  auto processor =
      make_processor((fixtures / "valid_constant_tone.onnx").string());
  DpdfnetControls controls;
  controls.attenuation_limit_db = 50.0;
  processor.set_controls(controls);
  std::vector<float> silence(300 * 480, 0.0f);
  const auto output = run_fade(processor, silence, 100, 200).output;
  std::vector<double> levels;
  for (size_t block = 0; (block + 1) * 480 <= output.size(); ++block) {
    double energy = 0.0;
    for (size_t i = block * 480; i < (block + 1) * 480; ++i)
      energy += static_cast<double>(output[i]) * output[i];
    levels.push_back(10.0 * std::log10(energy / 480.0 + 1e-30));
  }
  const double steady = levels[80];
  require(steady > -60.0, "constant-tone model produced no steady tone");
  const size_t silent = first_block(levels, 90, false, -250.0);
  const size_t audible = first_block(levels, silent, true, -250.0);
  require(audible > 150 && audible <= 201,
          "model output did not start fading in with the resume");
  require(levels[audible] > steady - 20.0 && levels[audible + 3] > steady - 6.0,
          "model output did not start fading in with the resume");
  for (size_t block = audible; block + 1 < levels.size(); ++block) {
    require(levels[block + 1] >= levels[block] - 0.1 &&
                levels[block] < steady + 0.5,
            "model output did not rise steadily to its level");
  }
  require(std::fabs(levels[audible + 20] - steady) < 0.5,
          "model output did not reach its level in 200 ms");
}

// A fade must keep the waveform continuous even when the model inverts the
// signal, where the heard transfer passes from -1 to +1.
void test_overload_fade_waveform(const std::filesystem::path &fixtures) {
  auto processor =
      make_processor((fixtures / "valid_delayed_negation.onnx").string());
  DpdfnetControls controls;
  controls.attenuation_limit_db = 50.0;
  processor.set_controls(controls);
  auto input = tone(300, 0.1f);
  const auto output = run_fade(processor, input, 100, 200).output;
  float steady_step = 0.0f;
  for (size_t i = 60 * 480; i < 90 * 480; ++i)
    steady_step = std::max(steady_step, std::fabs(output[i] - output[i - 1]));
  for (size_t i = 90 * 480; i < output.size(); ++i)
    require(std::fabs(output[i] - output[i - 1]) < 1.2f * steady_step,
            "overload fade broke the waveform at sample " + std::to_string(i));
}

void test_overload_pause_skips_model(const std::filesystem::path &fixtures) {
  auto processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  require(processor.disable_for_realtime_overload("test overload"),
          "overload pause did not open");
  // The model stays finite on silence, which carries the pause's 100 ms
  // fade-out. After it, input the model would reject must pass untouched.
  std::vector<float> silence(960, 0.0f);
  std::vector<float> data(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = static_cast<uint32_t>(data.size());
  size_t checked = 0;
  for (uint64_t index = 0; index < 18; ++index) {
    packet.data[0] = index < 6 ? silence.data() : data.data();
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    const auto result = processor.process(packet);
    require(!result.passed_through() && result.event == DpdfnetEvent::None,
            "overload pause ran the model after its fade-out");
    // Output lags the input by a packet and a hop, and the switch from
    // silence fades in through overlap-add.
    if (index >= 9 && result.disposition == DpdfnetDisposition::Processed) {
      ++checked;
      for (uint32_t frame = 0; frame < result.frames; ++frame)
        require(nearly_equal(result.data[0][frame], 0.1f, 1e-5f),
                "overload pause did not pass the delayed input through");
    }
  }
  require(checked > 6, "overload pause produced no delayed audio");
  require(processor.resume_after_overload(), "overload pause did not close");
  packet.timestamp = NS_PER_SECOND + 18 * 20'000'000;
  require(processor.process(packet).event == DpdfnetEvent::ProcessingFailure,
          "resume did not run the model again");
}

void test_lfe_channel(const std::filesystem::path &fixtures) {
  const std::string model = (fixtures / "valid_identity.onnx").string();
  const std::pair<size_t, size_t> layouts[] = {{2, 2}, {3, 2}, {4, 4},
                                               {5, 3}, {6, 3}, {8, 3}};
  for (const auto &[channels, lfe] : layouts) {
    auto bypass = make_processor(model, 48000, channels);
    auto wet = make_processor(model, 48000, channels);
    auto half = make_processor(model, 48000, channels);
    DpdfnetControls controls;
    controls.bypass = true;
    bypass.set_controls(controls);
    controls.bypass = false;
    wet.set_controls(controls);
    controls.wet_mix = 0.5;
    half.set_controls(controls);

    std::array<std::vector<float>, DPDFNET_MAX_AUDIO_PLANES> input;
    size_t processed = 0;
    for (uint64_t index = 0; index < 30; ++index) {
      DpdfnetAudioPacket packet;
      packet.frames = 480;
      packet.timestamp = NS_PER_SECOND + index * 10'000'000;
      for (size_t channel = 0; channel < channels; ++channel) {
        input[channel].resize(packet.frames);
        for (size_t i = 0; i < packet.frames; ++i)
          input[channel][i] = static_cast<float>(
              0.05 * std::sin((index * packet.frames + i) * 0.07 + channel));
        packet.data[channel] = input[channel].data();
      }
      const auto dry = bypass.process(packet);
      const auto full = wet.process(packet);
      const auto mixed = half.process(packet);
      if (full.disposition != DpdfnetDisposition::Processed)
        continue;
      require(dry.frames == full.frames && mixed.frames == full.frames,
              "LFE test processors drifted apart");
      ++processed;
      for (size_t channel = 0; channel < channels; ++channel) {
        for (uint32_t frame = 0; frame < full.frames; ++frame) {
          const float expected_wet =
              channel == lfe ? 0.0f : full.data[0][frame];
          require(full.data[channel][frame] == expected_wet,
                  "enhanced voice reached the wrong channels with " +
                      std::to_string(channels) + " channels");
          if (channel == lfe)
            require(nearly_equal(mixed.data[channel][frame],
                                 0.5f * dry.data[channel][frame]),
                    "LFE channel lost its dry share");
        }
      }
    }
    require(processed > 20, "LFE test produced no processed audio");
  }
}

void test_output_storage_survives_format_update(const std::string &model_path) {
  DpdfnetProcessor processor = make_processor(model_path);
  DpdfnetControls controls;
  controls.bypass = true;
  processor.set_controls(controls);

  std::vector<float> data(960, 0.0375f);
  float *returned = nullptr;
  uint32_t returned_frames = 0;
  uint64_t timestamp = NS_PER_SECOND;
  for (size_t attempt = 0; attempt < 4 && !returned; ++attempt) {
    DpdfnetAudioPacket packet;
    packet.data[0] = data.data();
    packet.frames = static_cast<uint32_t>(data.size());
    packet.timestamp = timestamp;
    const auto result = processor.process(packet);
    if (result.disposition == DpdfnetDisposition::Processed) {
      returned = result.data[0];
      returned_frames = result.frames;
    }
    timestamp += 20'000'000;
  }
  require(returned && returned_frames,
          "pointer-lifetime test did not receive processed audio");
  std::vector<float> expected(returned, returned + returned_frames);

  processor.set_format(96000, DPDFNET_MAX_AUDIO_PLANES);
  require(std::equal(expected.begin(), expected.end(), returned),
          "format update invalidated audio returned to OBS");
}

void test_model_activation_probe(const std::filesystem::path &fixtures) {
  for (const char *name :
       {"nonfinite_spectrum_output.onnx", "nonfinite_state_output.onnx",
        "runtime_loud_tone_output.onnx"}) {
    bool rejected = false;
    try {
      prepare_dpdfnet_model((fixtures / name).string());
    } catch (const std::exception &) {
      rejected = true;
    }
    require(rejected, std::string("activation probe accepted ") + name);
  }
  for (const char *name : {"runtime_nonfinite_spectrum_output.onnx",
                           "runtime_delayed_loud_tone_output.onnx"}) {
    const auto runtime_failure =
        prepare_dpdfnet_model((fixtures / name).string());
    require(runtime_failure.model != nullptr,
            std::string("activation probe rejected the runtime-only "
                        "failure fixture ") +
                name);
  }
}

// KissFFT allocates on every transform for a prime factor above 5, so those
// sizes are refused.
void test_stft_fft_sizes() {
  for (int n_fft : {960, 1024, 8192})
    StreamingStft stft(n_fft, n_fft / 2);
  for (int n_fft : {980, 1022}) {
    bool rejected = false;
    try {
      StreamingStft stft(n_fft, n_fft / 2);
    } catch (const std::exception &) {
      rejected = true;
    }
    require(rejected, "STFT accepted n_fft " + std::to_string(n_fft));
  }
}

void test_resampled_stream(const std::filesystem::path &fixtures,
                           uint32_t sample_rate) {
  // An identity model leaves the resamplers as the only change to the audio.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "valid_identity.onnx").string(), sample_rate);
  const uint32_t packet_frames = sample_rate / 100;
  std::vector<float> packet_data(packet_frames, 0.025f);
  uint64_t timestamp = NS_PER_SECOND;
  size_t processed = 0;
  size_t emitted = 0;
  for (size_t packet_index = 0; packet_index < 80; ++packet_index) {
    DpdfnetAudioPacket packet;
    packet.data[0] = packet_data.data();
    packet.frames = packet_frames;
    packet.timestamp = timestamp;
    const auto result = processor.process(packet);
    require(!result.passed_through(),
            "resampled path passed through despite active resamplers");
    if (result.disposition == DpdfnetDisposition::Processed) {
      ++processed;
      // The resamplers settle within the first 20 ms of output.
      for (uint32_t frame = 0; frame < result.frames; ++frame, ++emitted)
        require(emitted < sample_rate / 50 ||
                    nearly_equal(result.data[0][frame], 0.025f, 1e-5f),
                "resampled path changed the input level");
    }
    timestamp += 10'000'000;
  }
  require(processed > 60, "resampled path failed to reach steady state");

  const auto snapshot = processor.snapshot();
  processor.replace_resamplers(prepare_dpdfnet_resamplers(
      snapshot.sample_rate, snapshot.model_rate, snapshot.hop_size));
  processor.reset_state();
  std::fill(packet_data.begin(), packet_data.end(), 0.0f);
  processed = 0;
  for (size_t i = 0; i < 8; ++i) {
    DpdfnetAudioPacket packet;
    packet.data[0] = packet_data.data();
    packet.frames = packet_frames;
    packet.timestamp = 3 * NS_PER_SECOND + i * 10'000'000;
    const auto result = processor.process(packet);
    if (result.disposition == DpdfnetDisposition::Processed) {
      ++processed;
      for (uint32_t frame = 0; frame < result.frames; ++frame)
        require(std::fabs(result.data[0][frame]) < 1e-6f,
                "reset leaked earlier audio into the resampled path");
    }
  }
  require(processed > 4, "resampled path produced no audio after reset");
}

void test_resampled_timestamp_refresh(const std::string &model_path,
                                      uint32_t sample_rate) {
  // Bypass off, so the comparison sees the model and STFT lanes, not just
  // the dry audio.
  DpdfnetProcessor transitioned = make_processor(model_path, sample_rate);

  const uint32_t frames = sample_rate / 50;
  const uint64_t packet_ns = static_cast<uint64_t>(static_cast<double>(frames) /
                                                   sample_rate * NS_PER_SECOND);
  // Noise, because a constant level is suppressed to the limit with or
  // without leftover model state and would hide it.
  std::mt19937 rng(sample_rate);
  std::normal_distribution<float> noise(0.0f, 0.05f);
  std::vector<float> old_data(frames);
  std::vector<float> new_data(frames);
  for (auto &value : old_data)
    value = noise(rng);
  for (auto &value : new_data)
    value = noise(rng);
  DpdfnetAudioPacket packet;
  packet.data[0] = old_data.data();
  packet.frames = frames;
  // Enough audio that the model and STFT carry state into the jump.
  for (size_t index = 0; index < 10; ++index) {
    packet.timestamp = NS_PER_SECOND + index * packet_ns;
    transitioned.process(packet);
  }

  packet.data[0] = new_data.data();
  packet.timestamp = NS_PER_SECOND + 10 * packet_ns + 70'000'000;
  const auto discontinuity = transitioned.process(packet);
  require(discontinuity.event == DpdfnetEvent::ResamplerRefreshNeeded,
          "resampled timestamp jump did not request fresh resamplers");
  require(std::string(discontinuity.message.data()).find("moved 70.0 ms") !=
              std::string::npos,
          "resampled timestamp jump was logged without its size");
  require(transitioned.state().resampler_refresh_required,
          "resampled timestamp jump left stale resamplers active");

  const auto state = transitioned.state();
  transitioned.replace_resamplers(prepare_dpdfnet_resamplers(
      sample_rate, state.model_rate, state.hop_size));
  require(!transitioned.state().resampler_refresh_required,
          "fresh resamplers did not clear the refresh request");

  // The packet at the jump has already gone through unprocessed. Start the
  // reference with the same passthrough, but no pre-jump audio or model state.
  DpdfnetProcessor fresh;
  fresh.set_format(sample_rate, 1);
  fresh.replace_model(prepare_dpdfnet_model(model_path));
  require(fresh.process(packet).disposition == DpdfnetDisposition::Passthrough,
          "fresh processor did not start in passthrough");
  fresh.replace_resamplers(prepare_dpdfnet_resamplers(
      sample_rate, state.model_rate, state.hop_size));
  const uint64_t first_after_jump = packet.timestamp + packet_ns;
  uint64_t timestamp = first_after_jump;
  size_t compared = 0;
  for (size_t index = 0; index < 12; ++index) {
    packet.timestamp = timestamp;
    const auto result = transitioned.process(packet);
    require(result.event != DpdfnetEvent::TimestampDiscontinuity,
            "resampled timestamp jump was reported twice");
    if (!compared && result.frames)
      require(result.timestamp == first_after_jump,
              "resampler prefill repeated the end of a passed-through packet");
    compared += compare_results(result, fresh.process(packet));
    timestamp += packet_ns;
  }
  require(compared >= 4 * frames,
          "resampled timestamp refresh comparison saw no audio");
}

void test_format_transition_invalidates_resamplers(
    const std::string &model_path) {
  DpdfnetProcessor processor = make_processor(model_path, 44100);
  require(processor.state().resampling,
          "format transition test did not start resampled");
  processor.set_format(48000, 1);
  require(processor.state().resampler_refresh_required,
          "native format transition kept old resampler state valid");
  processor.release_invalid_resamplers();
  require(!processor.state().resampler_refresh_required &&
              !processor.state().resampling,
          "native format transition did not clear old resamplers");
  processor.set_format(96000, 1);
  require(processor.state().resampler_refresh_required,
          "non-native format transition did not request fresh resamplers");
  const auto state = processor.state();
  processor.replace_resamplers(prepare_dpdfnet_resamplers(
      state.sample_rate, state.model_rate, state.hop_size));
  require(processor.state().resampling,
          "non-native format transition did not activate fresh resamplers");
}

void test_resampled_model_replacement(const std::string &quality_model,
                                      const std::string &low_cpu_model) {
  constexpr uint32_t sample_rate = 44100;
  DpdfnetProcessor transitioned = make_processor(quality_model, sample_rate);
  std::vector<float> history(882, 0.04f);
  DpdfnetAudioPacket packet;
  packet.data[0] = history.data();
  packet.frames = static_cast<uint32_t>(history.size());
  packet.timestamp = NS_PER_SECOND;
  transitioned.process(packet);

  auto replacement = prepare_dpdfnet_model(low_cpu_model);
  const int model_rate = replacement.model->sample_rate();
  const int model_hop = replacement.model->hop_size();
  transitioned.replace_model(std::move(replacement));
  transitioned.replace_resamplers(
      prepare_dpdfnet_resamplers(sample_rate, model_rate, model_hop));
  DpdfnetProcessor fresh = make_processor(low_cpu_model, sample_rate);

  std::vector<float> post(441, -0.025f);
  size_t compared = 0;
  for (size_t index = 0; index < 20; ++index) {
    packet.data[0] = post.data();
    packet.frames = static_cast<uint32_t>(post.size());
    packet.timestamp = 2 * NS_PER_SECOND + index * 10'000'000;
    compared += compare_results(transitioned.process(packet),
                                fresh.process(packet));
  }
  require(compared >= 8 * post.size(),
          "resampled model replacement comparison saw no audio");
}

void test_model_handoff(const std::filesystem::path &fixtures) {
  const auto silence = (fixtures / "valid_delayed_silence.onnx").string();
  const auto invert = (fixtures / "valid_delayed_negation.onnx").string();
  const auto identity = (fixtures / "valid_delayed_identity.onnx").string();
  auto processor = make_processor(silence);
  const auto *original = processor.model();
  std::array<float, 480> input;
  input.fill(0.1f);
  const double floor = dpdfnet_db_to_amp(-24);
  for (int hop = 0; hop < 115; ++hop) {
    if (hop == 35 || hop == 64)
      processor.replace_model(prepare_dpdfnet_model(invert));
    if (hop == 38) {
      processor.replace_model(prepare_dpdfnet_model(silence));
      require(processor.model() == original,
              "reselection lost the live model state");
      require(processor.take_retired_model() != nullptr,
              "unused replacement was retained");
    }
    if (hop == 60)
      processor.replace_model(prepare_dpdfnet_model(identity));
    DpdfnetAudioPacket packet;
    packet.frames = 480;
    packet.timestamp = NS_PER_SECOND + hop * 10'000'000ULL;
    packet.data[0] = input.data();
    const auto result = processor.process(packet);
    if (hop < 5)
      continue;
    require(result.disposition == DpdfnetDisposition::Processed &&
                result.frames == 480 &&
                result.timestamp == packet.timestamp - 50'000'000 &&
                result.processed_hops == 1 && result.inference_hops == 1,
            "handoff interrupted the timeline or ran an extra inference");
    if (hop >= 60) {
      double gain = 1.0;
      if (hop < 69)
        gain = std::pow(floor, (69 - hop) / 10.0);
      else if (hop >= 73)
        gain = 2 * std::pow(floor, std::min(20, hop - 72) / 20.0) - 1;
      require(std::abs(result.data[0][479] / input[479] - gain) < 1e-4,
              "wrong suppression depth at handoff hop " + std::to_string(hop));
      auto retired = processor.take_retired_model();
      require(result.previous_model_hops == (hop < 69 ? 1u : 0u) &&
                  (hop == 69 ? retired.get() == original : !retired),
              "live model retired at the wrong hop");
    }
  }
}

void test_failure_during_handoff(const std::filesystem::path &fixtures) {
  // The old model fails on the first hop of its fade-out. The new one
  // fails on every non-silent hop, starting on a later callback.
  auto processor = make_processor(
      (fixtures / "runtime_delayed_nonfinite_spectrum_output.onnx").string());
  std::array<float, 480> input;
  input.fill(0.1f);
  DpdfnetAudioPacket packet;
  packet.data[0] = input.data();
  packet.frames = 480;
  packet.timestamp = NS_PER_SECOND;
  const auto feed = [&] {
    auto output = processor.process(packet);
    packet.timestamp += 10'000'000;
    return output;
  };
  for (int i = 0; i < 7; ++i)
    require(feed().event == DpdfnetEvent::None, "old model failed too soon");
  processor.replace_model(prepare_dpdfnet_model(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string()));
  const auto old = feed();
  require(old.previous_model_hops == 1 &&
              old.event == DpdfnetEvent::ProcessingFailure &&
              processor.has_retired_model(),
          "fault during the fade did not retire the failing model");
  require(!processor.state().consecutive_failures &&
              processor.snapshot().last_error.empty(),
          "replacement inherited the retiring model's failure");
  int attempts = 0;
  for (int i = 0; i < 10 && !processor.state().processing_disabled; ++i) {
    const auto result = feed();
    if (result.inference_hops && ++attempts == 1)
      require(result.event == DpdfnetEvent::ProcessingFailure,
              "replacement's first failure was not reported");
  }
  require(attempts == 3 && processor.state().processing_disabled,
          "replacement did not get three attempts of its own");
}

void test_paused_model_reselection(const std::filesystem::path &fixtures) {
  const auto path = (fixtures / "valid_delayed_negation.onnx").string();
  auto switched = make_processor(path);
  auto retried = make_processor(path);
  std::array<float, 480> input;
  for (int hop = 0; hop < 90; ++hop) {
    if (hop == 30) {
      switched.disable_for_realtime_overload("test overload");
      retried.disable_for_realtime_overload("test overload");
    }
    if (hop == 55) {
      const auto *stopped = switched.model();
      auto old = switched.replace_model(prepare_dpdfnet_model(
          (fixtures / "valid_delayed_identity.onnx").string()));
      require(old.model.get() == stopped, "switch retained the stopped model");
      switched.replace_model(prepare_dpdfnet_model(path));
      require(retried.resume_after_overload(), "reference did not resume");
    }
    input.fill(hop < 40 ? 0.02f : -0.12f);
    DpdfnetAudioPacket packet;
    packet.frames = 480;
    packet.timestamp = NS_PER_SECOND + hop * 10'000'000ULL;
    packet.data[0] = input.data();
    const auto output = switched.process(packet);
    const auto reference = retried.process(packet);
    require(output.inference_hops == reference.inference_hops,
            "reselection ran the wrong number of inferences");
    compare_results(output, reference);
  }
}

void test_cold_handoff_cadence(const std::filesystem::path &fixtures) {
  auto processor = make_processor(
      (fixtures / "valid_delayed_identity.onnx").string(), 48000, 2);
  for (int hop = 0; hop < 50; ++hop) {
    if (hop == 20)
      processor.reset_state();
    if (hop == 35) {
      DpdfnetControls controls;
      controls.input_channel = 1;
      processor.set_controls(controls);
    }
    DpdfnetAudioPacket packet;
    packet.frames = 480;
    packet.timestamp = NS_PER_SECOND + hop * 10'000'000ULL;
    const auto result = processor.process(packet);
    if (hop >= 5)
      require(result.disposition == DpdfnetDisposition::Processed &&
                  result.frames == packet.frames &&
                  result.timestamp == packet.timestamp - 50'000'000,
              "cold change broke the 10 ms packet cadence");
  }
}

void test_cold_handoff(const std::filesystem::path &fixtures, uint32_t rate,
                       bool bypass) {
  const auto path = [&](const char *name) {
    return (fixtures / name).string();
  };
  auto processor = make_processor(path("valid_delayed_identity.onnx"), rate, 2);
  DpdfnetControls controls;
  controls.bypass = bypass;
  processor.set_controls(controls);
  const auto fresh_resamplers = [&] {
    const auto *model = processor.model();
    processor.replace_resamplers(prepare_dpdfnet_resamplers(
        rate, model->sample_rate(), model->hop_size()));
  };
  const auto replace = [&](const char *name) {
    auto bundle = prepare_dpdfnet_model(path(name));
    auto resamplers = prepare_dpdfnet_resamplers(
        rate, bundle.model->sample_rate(), bundle.model->hop_size());
    prefill_dpdfnet_model_bundle(bundle, 2, resamplers.prefill_frames());
    processor.replace_model(std::move(bundle));
    processor.replace_resamplers(std::move(resamplers), false);
  };
  const auto marker = [](int ch, int64_t frame) {
    return frame < 0 ? 0.0f
                     : (ch ? -1.0f : 1.0f) *
                           static_cast<float>(frame % 1009 + 1) / 4096.0f;
  };
  constexpr uint32_t sizes[] = {137, 511, 8192, 1, 439, 1024};
  int64_t sent = 0, next = 0, silence_until = 0;
  bool heard = false, heard_after_switch = false;
  for (size_t n = 0; n < 130; ++n) {
    if (n == 18 || n == 19 || n == 37 || n == 54 || n == 75) {
      silence_until = sent;
      if (n == 18 || n == 19) {
        processor.reset_state();
        fresh_resamplers();
      } else if (n == 37) {
        controls.input_channel = 1;
        processor.set_controls(controls);
        fresh_resamplers();
      } else {
        // The 8 kHz model retains more than one full-size OBS packet.
        replace(n == 54 ? "valid_extreme_capacity.onnx"
                        : "valid_delayed_identity.onnx");
      }
    }
    DpdfnetAudioPacket packet;
    packet.frames = sizes[n % std::size(sizes)];
    packet.timestamp = NS_PER_SECOND + sent * NS_PER_SECOND / rate;
    std::array<std::vector<float>, 2> input;
    for (int ch = 0; ch < 2; ++ch) {
      input[ch].resize(packet.frames);
      for (uint32_t i = 0; i < packet.frames; ++i)
        input[ch][i] = marker(ch, sent + i);
      packet.data[ch] = input[ch].data();
    }
    sent += packet.frames;
    const auto result = processor.process(packet);
    require(!result.passed_through() && result.event == DpdfnetEvent::None,
            "cold handoff failed open");
    if (!result.frames)
      continue;
    const int64_t first = std::llround((static_cast<int64_t>(result.timestamp) -
                                        static_cast<int64_t>(NS_PER_SECOND)) *
                                       (rate / 1e9));
    require(!heard || first == next,
            "cold handoff lost or repeated capture timestamps");
    heard = true;
    next = first + result.frames;
    require(result.frames <= DPDFNET_MAX_REALTIME_PACKET_FRAMES,
            "oversized boundary output");
    for (uint32_t i = 0; i < result.frames; ++i) {
      for (int ch = 0; ch < 2; ++ch) {
        if (bypass)
          require(result.data[ch][i] == marker(ch, first + i),
                  "cold handoff changed bypass audio");
        else if (silence_until && first + i < silence_until)
          require(result.data[ch][i] == 0,
                  "cold handoff leaked discarded audio");
        else if (n > 90 && result.data[ch][i] < -0.02f)
          heard_after_switch = true;
      }
    }
  }
  require(sent - next < rate / 10 && (bypass || heard_after_switch),
          "cold handoff did not reach live audio on the selected channel");
}

std::vector<float> make_signal(size_t frames, int kind) {
  std::vector<float> signal(frames, 0.0f);
  std::mt19937 rng(1234 + kind);
  std::normal_distribution<float> noise(0.0f, 0.01f);
  for (size_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / 48000.0;
    switch (kind) {
    case 0:
      break;
    case 1:
      if (i == 1200)
        signal[i] = 0.5f;
      break;
    case 2:
      signal[i] = noise(rng);
      break;
    case 3:
      signal[i] = static_cast<float>(0.03 * std::sin(2.0 * kPi * 60.0 * t));
      break;
    case 4:
      signal[i] = static_cast<float>(0.04 * std::sin(2.0 * kPi * 140.0 * t) +
                                     0.02 * std::sin(2.0 * kPi * 280.0 * t));
      break;
    default:
      if (i % 4000 == 0)
        signal[i] = 0.35f;
      signal[i] += noise(rng);
      break;
    }
  }
  return signal;
}

void test_mix_ramps(const std::filesystem::path &fixtures) {
  for (uint32_t rate : {48000, 96000}) {
    auto processor = make_processor(
        (fixtures / "valid_delayed_silence.onnx").string(), rate, 2);
    DpdfnetControls controls;
    controls.attenuation_limit_db = 60.0;
    controls.wet_mix = 0.0;
    processor.set_controls(controls);
    std::vector<float> input(rate / 100, 0.125f);
    DpdfnetAudioPacket packet;
    packet.data[0] = packet.data[1] = input.data();
    packet.frames = static_cast<uint32_t>(input.size());
    packet.timestamp = NS_PER_SECOND;
    const auto feed = [&] {
      const auto result = processor.process(packet);
      packet.timestamp += 10'000'000;
      require(result.event == DpdfnetEvent::None, "mix ramp processing failed");
      return result;
    };
    for (int i = 0; i < 24; ++i)
      feed();
    const auto check_ramp = [&](float from, float to) {
      processor.set_controls(controls);
      size_t samples = 0;
      for (int i = 0; i < 3; ++i) {
        const auto result = feed();
        require(result.disposition == DpdfnetDisposition::Processed,
                "mix ramp interrupted output");
        for (uint32_t frame = 0; frame < result.frames; ++frame) {
          const float t = std::min(1.0f, static_cast<float>(++samples) /
                                             static_cast<float>(rate / 100));
          const float expected = from + t * (to - from);
          for (size_t ch = 0; ch < 2; ++ch)
            require(nearly_equal(result.data[ch][frame], expected, 2e-5f),
                    "gain or wet mix stepped or ramped at the wrong rate");
        }
      }
      require(samples > rate / 100, "mix ramp never reached its target");
    };
    controls.output_gain = 2.0f;
    check_ramp(0.125f, 0.25f);
    controls.wet_mix = 1.0;
    check_ramp(0.25f, 0.00025f);

    controls.wet_mix = 0.0;
    processor.set_controls(controls);
    if (rate == 48000) {
      processor.reset_stream();
    } else {
      processor.set_format(48000, 1);
      processor.release_invalid_resamplers();
      packet.frames = 480;
    }
    size_t emitted = 0;
    for (int i = 0; i < 12; ++i) {
      const auto result = feed();
      if (result.disposition != DpdfnetDisposition::Processed)
        continue;
      for (uint32_t frame = 0; frame < result.frames; ++frame)
        require(result.data[0][frame] == 0.25f,
                "stream or format reset retained the previous mix ramp");
      emitted += result.frames;
    }
    require(emitted >= 480, "post-reset mix test saw no audio");
  }
}

// Compare the transition with both reference lanes, then require the same
// samples as a model that ran continuously under the new setting.
void test_bypass_keeps_model_warm(const std::string &model_path) {
  DpdfnetProcessor toggled = make_processor(model_path);
  DpdfnetProcessor enhanced = make_processor(model_path);
  DpdfnetProcessor bypassed = make_processor(model_path);
  DpdfnetControls bypass;
  bypass.bypass = true;
  bypassed.set_controls(bypass);

  std::vector<float> signal = make_signal(48000, 2);
  constexpr uint32_t frames = 480;
  size_t compared_bypassed = 0;
  size_t compared_after = 0;
  for (size_t index = 0; index * frames < signal.size(); ++index) {
    if (index == 30 || index == 60)
      toggled.set_controls(index == 30 ? bypass : DpdfnetControls{});
    DpdfnetAudioPacket packet;
    packet.data[0] = signal.data() + index * frames;
    packet.frames = frames;
    packet.timestamp = NS_PER_SECOND + index * 10'000'000;
    const auto result = toggled.process(packet);
    const auto reference_enhanced = enhanced.process(packet);
    const auto reference_bypassed = bypassed.process(packet);
    if (index == 30 || index == 60) {
      require(result.frames == frames && reference_bypassed.frames == frames &&
                  reference_enhanced.frames == frames,
              "bypass toggle interrupted output");
      for (uint32_t i = 0; i < frames; ++i) {
        const float t = static_cast<float>(i + 1) / frames;
        const float dry = index == 30 ? t : 1.0f - t;
        const float expected = dry * reference_bypassed.data[0][i] +
                               (1.0f - dry) * reference_enhanced.data[0][i];
        require(nearly_equal(result.data[0][i], expected),
                "bypass toggle did not crossfade the two warm lanes");
      }
    } else if (index > 30 && index < 60) {
      compared_bypassed += compare_results(result, reference_bypassed);
    } else {
      const size_t compared = compare_results(result, reference_enhanced);
      if (index >= 60)
        compared_after += compared;
    }
  }
  require(compared_bypassed >= 25 * frames,
          "bypass comparison saw too little audio");
  require(compared_after >= 35 * frames,
          "comparison after bypass saw too little audio");
}

// Sound after a long digital silence, as from a noise gate, must come out like
// the start of a fresh stream, not at the level of a model tuned to silence.
void test_sound_after_digital_silence(const std::string &model_path) {
  DpdfnetProcessor gated = make_processor(model_path);
  DpdfnetProcessor fresh = make_processor(model_path);
  constexpr uint32_t frames = 480;
  constexpr size_t gate_closes = 30;
  constexpr size_t fresh_starts = 60;
  constexpr size_t gate_opens = 80;
  std::vector<float> signal = make_signal(110 * frames, 2);
  std::fill(signal.begin() + gate_closes * frames,
            signal.begin() + gate_opens * frames, 0.0f);
  size_t compared = 0;
  for (size_t index = 0; index * frames < signal.size(); ++index) {
    DpdfnetAudioPacket packet;
    packet.data[0] = signal.data() + index * frames;
    packet.frames = frames;
    packet.timestamp = NS_PER_SECOND + index * 10'000'000;
    const auto result = gated.process(packet);
    if (index < fresh_starts)
      continue;
    const auto reference = fresh.process(packet);
    if (index >= gate_opens)
      compared += compare_results(result, reference);
  }
  require(compared == 30 * frames, "too little sound after the silence");
}

void test_signal_integrity(const std::string &model_path) {
  DpdfnetProcessor processor = make_processor(model_path);
  DpdfnetControls controls;
  controls.attenuation_limit_db = 24.0;
  controls.wet_mix = 1.0;
  controls.output_gain = 1.0f;
  processor.set_controls(controls);

  for (int kind = 0; kind < 6; ++kind) {
    auto signal = make_signal(48000, kind);
    processor.reset_state();
    const auto first = process_signal(processor, signal);
    processor.reset_state();
    const auto second = process_signal(processor, signal);
    require(first == second, "reset did not produce deterministic output");

    double input = 0.0;
    double output = 0.0;
    for (size_t i = 0; i < signal.size(); ++i) {
      input += static_cast<double>(signal[i]) * signal[i];
      output += static_cast<double>(first[i]) * first[i];
    }
    if (kind == 0) {
      require(output < 1e-9, "silence test produced audible output");
      continue;
    }
    // None of the signals is speech, so the model suppresses each one to
    // about the attenuation limit, and the limit stops it going further.
    const double gain_db = 10.0 * std::log10(output / input);
    require(gain_db > -controls.attenuation_limit_db - 1.0 &&
                gain_db < -controls.attenuation_limit_db / 2.0,
            "signal kind " + std::to_string(kind) + " changed level by " +
                std::to_string(gain_db) + " dB");
  }
}

void test_circuit_breaker(const std::filesystem::path &fixture_directory) {
  const auto bad_model =
      (fixture_directory / "runtime_nonfinite_spectrum_output.onnx").string();
  DpdfnetProcessor processor = make_processor(bad_model);
  std::vector<float> data(960, 0.1f);
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    DpdfnetAudioPacket packet;
    packet.data[0] = data.data();
    packet.frames = 960;
    packet.timestamp = NS_PER_SECOND + attempt * 20'000'000;
    const auto result = processor.process(packet);
    require(result.disposition == DpdfnetDisposition::Passthrough,
            "failed model did not pass audio through");
    if (attempt == 1)
      require(result.event == DpdfnetEvent::ProcessingFailure,
              "first processing failure was not reported");
    if (attempt == 3)
      require(result.event == DpdfnetEvent::CircuitOpened,
              "third processing failure did not open the circuit");
  }
  require(processor.snapshot().processing_disabled,
          "open circuit was not retained");

  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = 960;
  packet.timestamp = 2 * NS_PER_SECOND;
  require(processor.process(packet).event == DpdfnetEvent::None,
          "open circuit retried inference");
  processor.reset_state();
  require(!processor.snapshot().processing_disabled,
          "Reset did not close the circuit");
  require(processor.process(packet).event == DpdfnetEvent::ProcessingFailure,
          "Reset did not retry inference");
}

// A fault that takes several hops to develop must still open the circuit. The
// hops that succeed between two failures do not clear the count.
void test_delayed_failure_opens_circuit(const std::filesystem::path &fixtures) {
  // Fails on its seventh hop after every reset.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_delayed_nonfinite_spectrum_output.onnx").string());
  std::vector<float> data(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = 960;
  unsigned reported = 0;
  bool opened = false;
  for (uint64_t index = 0; index < 40 && !opened; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    const auto result = processor.process(packet);
    reported += result.event == DpdfnetEvent::ProcessingFailure;
    opened = result.event == DpdfnetEvent::CircuitOpened;
  }
  require(opened && processor.snapshot().processing_disabled,
          "a fault that develops over several hops never opened the circuit");
  require(reported == 1, "a repeating fault was reported more than once");
}

// One failure is forgotten after ten seconds of clean audio, and not before.
void test_failure_count_recovery(const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  uint64_t index = 0;
  const auto feed = [&](std::vector<float> &data) {
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + index++ * 20'000'000;
    return processor.process(packet);
  };
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "the failing packet did not fail inference");
  // The first packet after a failure fills the window and yields one hop.
  for (int packets = 0; packets < 450; ++packets)
    feed(silence);
  require(processor.state().consecutive_failures == 1,
          "nine clean seconds cleared a failure");
  for (int packets = 0; packets < 51; ++packets)
    feed(silence);
  require(processor.state().consecutive_failures == 0,
          "ten clean seconds did not clear a failure");
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "a failure after recovery was not reported");
}

// Two failures less than ten clean seconds apart stay on the count, so a
// third opens the circuit.
void test_spaced_failures_open_circuit(const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  uint64_t index = 0;
  const auto feed = [&](std::vector<float> &data) {
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + index++ * 20'000'000;
    return processor.process(packet);
  };
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "the first failing packet did not fail inference");
  for (int packets = 0; packets < 250; ++packets)
    feed(silence);
  require(feed(tone).event == DpdfnetEvent::None &&
              processor.state().consecutive_failures == 2,
          "a second failure five seconds later was not counted");
  for (int packets = 0; packets < 450; ++packets)
    feed(silence);
  require(feed(tone).event == DpdfnetEvent::CircuitOpened,
          "a third failure nine seconds later did not open the circuit");
}

// Only hops the model ran count toward the clean run. During an overload
// pause the audio keeps flowing without it and proves nothing.
void test_paused_hops_do_not_clear_failures(
    const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  uint64_t index = 0;
  const auto feed = [&](std::vector<float> &data) {
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + index++ * 20'000'000;
    return processor.process(packet);
  };
  for (int packets = 0; packets < 4; ++packets)
    feed(silence);
  require(processor.disable_for_realtime_overload("test overload"),
          "overload pause did not open");
  // The fade-out still runs the model, which fails and then stays stopped.
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "the fade-out did not fail inference");
  for (int packets = 0; packets < 510; ++packets)
    feed(silence);
  require(processor.state().consecutive_failures == 1,
          "hops without the model cleared a failure");
}

// A clean hop counts toward the recovery even when a later hop in the same
// callback fails, so the count does not depend on where packets split.
void test_recovery_counts_each_hop(const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  // Silent through its first hop, tone in its second.
  std::vector<float> late_tone(960, 0.0f);
  std::fill(late_tone.begin() + 480, late_tone.end(), 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  uint64_t index = 0;
  const auto feed = [&](std::vector<float> &data) {
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + index++ * 20'000'000;
    return processor.process(packet);
  };
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "the failing packet did not fail inference");
  // The first packet after a failure yields one hop and the rest two each,
  // so this is 999 clean hops.
  for (int packets = 0; packets < 500; ++packets)
    feed(silence);
  require(processor.state().consecutive_failures == 1,
          "999 clean hops cleared a failure");
  // The first hop is the thousandth clean one, so the second hop's failure is
  // a new first failure.
  require(feed(late_tone).event == DpdfnetEvent::ProcessingFailure &&
              processor.state().consecutive_failures == 1,
          "a clean hop before a failure in the same packet was not counted");
}

// An overload pause neither forgives earlier failures nor reports them again,
// so a third failure during a pause's fade-out still opens the circuit.
void test_overload_keeps_failure_history(
    const std::filesystem::path &fixtures) {
  // Passes silence through and fails inference on anything else.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string());
  std::vector<float> silence(960, 0.0f);
  std::vector<float> tone(960, 0.1f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  uint64_t index = 0;
  const auto feed = [&](std::vector<float> &data) {
    packet.data[0] = data.data();
    packet.timestamp = NS_PER_SECOND + index++ * 20'000'000;
    return processor.process(packet);
  };
  require(feed(tone).event == DpdfnetEvent::ProcessingFailure,
          "the first failing packet did not fail inference");
  require(processor.disable_for_realtime_overload("test overload") &&
              processor.snapshot().last_error == "test overload",
          "an overload pause did not report its own message");
  require(processor.resume_after_overload(), "overload pause did not close");
  const auto snapshot = processor.snapshot();
  require(snapshot.consecutive_failures == 1 &&
              snapshot.last_error.find("non-finite") != std::string::npos,
          "an overload pause cleared a failure");
  require(feed(tone).event == DpdfnetEvent::None &&
              processor.state().consecutive_failures == 2,
          "a failure after an overload pause was reported again or not "
          "counted");
  // Clean output, so the pause fades out through the model.
  for (int packets = 0; packets < 4; ++packets)
    feed(silence);
  require(processor.disable_for_realtime_overload("test overload"),
          "the second overload pause did not open");
  require(feed(tone).event == DpdfnetEvent::CircuitOpened,
          "a third failure during an overload pause did not open the circuit");
  require(!processor.resume_after_overload() &&
              processor.snapshot().processing_disabled,
          "an overload retry reopened a failed circuit");
}

// Output that grows away from the input is a fault. It is stopped at 8 times
// the input, and repeating it opens the circuit.
void test_runaway_output_opens_circuit(const std::filesystem::path &fixtures) {
  // Triples its gain on every hop after a reset.
  DpdfnetProcessor processor = make_processor(
      (fixtures / "runtime_growing_spectrum_output.onnx").string());
  // One hop per packet, so every hop before the refused one is heard.
  std::vector<float> data(480, 0.1f);
  DpdfnetAudioPacket packet;
  packet.data[0] = data.data();
  packet.frames = 480;
  float loudest = 0.0f;
  bool opened = false;
  for (uint64_t index = 0; index < 40 && !opened; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 10'000'000;
    const auto result = processor.process(packet);
    if (result.disposition == DpdfnetDisposition::Processed) {
      for (uint32_t frame = 0; frame < result.frames; ++frame)
        loudest = std::max(loudest, std::fabs(result.data[0][frame]));
    }
    if (result.event == DpdfnetEvent::ProcessingFailure)
      require(std::string(result.message.data()).find("exceeded its input") !=
                  std::string::npos,
              "runaway output failed for another reason");
    opened = result.event == DpdfnetEvent::CircuitOpened;
  }
  require(opened && processor.snapshot().processing_disabled,
          "runaway output never opened the circuit");
  // The gain reaches 3 before the hop at 9 is refused.
  require(loudest > 0.2f && loudest < 0.81f,
          "runaway output peaked at " + std::to_string(loudest) +
              " for an input of 0.1");
}

// With silent input there is nothing to compare the output with, so only
// loud output is a fault. A quiet residual is the model's own business.
void test_output_check_on_silent_input(const std::filesystem::path &fixtures) {
  std::vector<float> silence(960, 0.0f);
  DpdfnetAudioPacket packet;
  packet.data[0] = silence.data();
  packet.frames = 960;
  // A tone at 10 in one bin, about -35 dBFS, whatever the input.
  DpdfnetProcessor quiet =
      make_processor((fixtures / "valid_constant_tone.onnx").string());
  // The same tone at 1000, about 5 dB over full scale, from its second hop.
  // A model loud from the first is refused before it is activated.
  DpdfnetProcessor loud = make_processor(
      (fixtures / "runtime_delayed_loud_tone_output.onnx").string());
  for (uint64_t index = 0; index < 10; ++index) {
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    require(quiet.process(packet).event == DpdfnetEvent::None,
            "a quiet residual on silent input was treated as a fault");
  }
  packet.timestamp = NS_PER_SECOND;
  require(loud.process(packet).event == DpdfnetEvent::None,
          "the first hop of the late loud model failed");
  packet.timestamp += 20'000'000;
  const auto result = loud.process(packet);
  require(result.event == DpdfnetEvent::ProcessingFailure &&
              result.disposition == DpdfnetDisposition::DelayedPassthrough &&
              result.timestamp == NS_PER_SECOND + 10'000'000 &&
              result.frames == silence.size() &&
              std::equal(silence.begin(), silence.end(), result.data[0]) &&
              std::string(result.message.data()).find("exceeded its input") !=
                  std::string::npos,
          "loud output on silent input was not refused");
}

// A model with an output delay still emits a burst after its input has gone
// silent. The comparison looks back far enough to see where it came from.
void test_output_check_allows_delayed_output(
    const std::filesystem::path &fixtures) {
  // Returns its input four hops late.
  DpdfnetProcessor processor =
      make_processor((fixtures / "valid_delayed_identity.onnx").string());
  std::vector<float> burst(960, 0.5f);
  std::vector<float> silence(960, 0.0f);
  DpdfnetAudioPacket packet;
  packet.frames = 960;
  for (uint64_t index = 0; index < 40; ++index) {
    packet.data[0] = index < 5 ? burst.data() : silence.data();
    packet.timestamp = NS_PER_SECOND + index * 20'000'000;
    require(processor.process(packet).event == DpdfnetEvent::None,
            "delayed output after the input went silent was treated as a "
            "fault");
  }
}

// Audio far outside a microphone's range must not look like a fault: levels
// above full scale, clicks, a burst cut to digital silence, and near silence.
void test_output_check_passes_stress_audio(const std::string &model_path) {
  DpdfnetProcessor processor = make_processor(model_path);
  std::vector<float> signal(4 * 48000, 0.0f);
  std::mt19937 rng(2718);
  std::normal_distribution<float> noise(0.0f, 1.0f);
  for (size_t i = 0; i < 48000; ++i)
    signal[i] = 3.0f * noise(rng);
  for (size_t i = 48000; i < 2 * 48000; i += 4800)
    signal[i] = 1.0f;
  for (size_t i = 2 * 48000; i < 2 * 48000 + 9600; ++i)
    signal[i] = 0.3f * noise(rng);
  for (size_t i = 3 * 48000; i < 4 * 48000; ++i)
    signal[i] = 1e-4f * noise(rng);
  // process_signal fails on any packet the processor passes through.
  process_signal(processor, signal);
  require(processor.state().consecutive_failures == 0,
          "stress audio was counted as a processing failure");
}

void test_resampled_failure_refresh(
    const std::filesystem::path &fixture_directory) {
  constexpr uint32_t sample_rate = 44100;
  const auto bad_model =
      (fixture_directory / "runtime_nonfinite_spectrum_output.onnx").string();
  DpdfnetProcessor processor = make_processor(bad_model, sample_rate);
  std::vector<float> data(sample_rate / 50, 0.1f);
  for (unsigned attempt = 1; attempt <= 3; ++attempt) {
    DpdfnetAudioPacket packet;
    packet.data[0] = data.data();
    packet.frames = static_cast<uint32_t>(data.size());
    packet.timestamp = NS_PER_SECOND + attempt * 20'000'000;
    const auto result = processor.process(packet);
    require(result.disposition == DpdfnetDisposition::Passthrough,
            "resampled model failure did not fail open");
    require(processor.state().resampler_refresh_required,
            "resampled model failure left stale resamplers active");
    if (attempt < 3) {
      require(result.resampler_refresh_needed,
              "retryable resampled failure did not request fresh resamplers");
      // A packet that arrives before the rebuild passes through quietly.
      packet.timestamp += 20'000'000;
      const auto waiting = processor.process(packet);
      require(waiting.disposition == DpdfnetDisposition::Passthrough &&
                  waiting.event == DpdfnetEvent::None,
              "a rebuild after a failure was reported as a rate mismatch");
      const auto state = processor.state();
      processor.replace_resamplers(prepare_dpdfnet_resamplers(
          sample_rate, state.model_rate, state.hop_size));
    } else {
      require(result.event == DpdfnetEvent::CircuitOpened,
              "third resampled failure did not open the circuit");
      require(!result.resampler_refresh_needed,
              "open circuit requested an unnecessary resampler rebuild");
    }
  }
}

template <typename Function>
bool run_test(const char *name, Function function) {
  try {
    function();
    std::cout << "PASS " << name << "\n";
    return true;
  } catch (const std::exception &ex) {
    std::cerr << "FAIL " << name << ": " << ex.what() << "\n";
    return false;
  }
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 4) {
    std::cerr << "usage: obs-dpdfnet-tests <dpdfnet8.onnx> <dpdfnet2.onnx> "
                 "<fixture-directory>\n";
    return 2;
  }

  const std::string quality_model = argv[1];
  const std::string low_cpu_model = argv[2];
  const std::filesystem::path fixtures = argv[3];
  bool passed = true;
  passed =
      run_test("DPDFNet2 native state isolation and fallback",
               [&] {
                 test_native_instances(low_cpu_model, DpdfnetBackend::Ceva2);
               }) &&
      passed;
  passed =
      run_test("DPDFNet8 native state isolation and fallback",
               [&] {
                 test_native_instances(quality_model, DpdfnetBackend::Ceva8);
               }) &&
      passed;
  passed = run_test("ring", test_ring) && passed;
  passed =
      run_test("realtime budget guard", test_realtime_budget_guard) && passed;
  passed = run_test("overload retry schedule", test_overload_retry_schedule) &&
           passed;
  passed = run_test("model selection migration",
                    [&] {
                      test_model_selection_migration(quality_model,
                                                     low_cpu_model, fixtures);
                    }) &&
           passed;
  passed = run_test("UTF-8 model path",
                    [&] { test_utf8_model_path(fixtures); }) &&
           passed;
  passed = run_test("model activation probe",
                    [&] { test_model_activation_probe(fixtures); }) &&
           passed;
  passed = run_test("STFT FFT sizes", [&] { test_stft_fft_sizes(); }) && passed;
  passed = run_test("mix all channels",
                    [&] { test_mix_all_channels(fixtures); }) &&
           passed;
  passed = run_test("timestamp jump survives a failure",
                    [&] { test_discontinuity_survives_failure(fixtures); }) &&
           passed;
  passed = run_test("empty resampler replacement is a no-op",
                    [&] {
                      test_empty_resampler_replacement_is_noop(low_cpu_model);
                    }) &&
           passed;
  passed = run_test("extreme model contract realtime capacity",
                    test_extreme_contract_capacity_plan) &&
           passed;
  passed = run_test("extreme model contract stream",
                    [&] { test_extreme_contract_stream(fixtures); }) &&
           passed;
  passed =
      run_test("capacity failure diagnostics",
               [&] { test_capacity_failure_diagnostics(low_cpu_model); }) &&
      passed;
  passed =
      run_test("capacity invariant diagnostic",
               [&] { test_capacity_invariant_diagnostic(low_cpu_model); }) &&
      passed;
  passed = run_test("non-finite microphone samples",
                    [&] { test_nonfinite_input(fixtures); }) &&
           passed;
  passed = run_test("settings changes during recovery",
                    [&] { test_change_during_recovery(fixtures); }) &&
           passed;
  const auto faulty =
      (fixtures / "runtime_nonfinite_spectrum_output.onnx").string();
  for (uint32_t rate : {48000, 44100, 96000}) {
    passed = run_test("inference failure timeline",
                      [&] { test_failure_timeline(faulty, rate, false); }) &&
             passed;
    passed = run_test("oversized packet timeline",
                      [&] { test_failure_timeline(low_cpu_model, rate, true); }) &&
             passed;
    passed = run_test("processed mix after recovery",
                      [&] { test_wet_recovery(fixtures, rate); }) &&
             passed;
  }
  passed = run_test("realtime overload disable",
                    [&] { test_realtime_overload_disable(low_cpu_model); }) &&
           passed;
  passed = run_test("overload pause continuity",
                    [&] { test_overload_pause_continuity(fixtures); }) &&
           passed;
  passed = run_test("overload pause fades",
                    [&] { test_overload_pause_fades(low_cpu_model); }) &&
           passed;
  passed = run_test("overload fade envelope",
                    [&] { test_overload_fade_envelope(fixtures); }) &&
           passed;
  passed = run_test("interrupted overload fade",
                    [&] { test_overload_fade_interrupted(fixtures); }) &&
           passed;
  passed = run_test("overload pause during startup",
                    [&] { test_overload_pause_during_startup(fixtures); }) &&
           passed;
  passed = run_test("failure reports inference",
                    [&] { test_failure_reports_inference(fixtures); }) &&
           passed;
  passed = run_test("overload fade-out inference",
                    [&] { test_overload_fade_out_inference(fixtures); }) &&
           passed;
  passed = run_test("overload fade gain bound",
                    [&] { test_overload_fade_gain_bound(low_cpu_model); }) &&
           passed;
  passed = run_test("overload fade of model residual",
                    [&] { test_overload_fade_model_residual(fixtures); }) &&
           passed;
  passed = run_test("overload fade waveform",
                    [&] { test_overload_fade_waveform(fixtures); }) &&
           passed;
  passed = run_test("overload pause skips the model",
                    [&] { test_overload_pause_skips_model(fixtures); }) &&
           passed;
  passed =
      run_test("LFE channel", [&] { test_lfe_channel(fixtures); }) && passed;
  passed = run_test("returned audio survives format update",
                    [&] {
                      test_output_storage_survives_format_update(low_cpu_model);
                    }) &&
           passed;
  passed = run_test("output gain and wet mix ramps",
                    [&] { test_mix_ramps(fixtures); }) &&
           passed;
  passed = run_test("bypass keeps the model warm",
                    [&] { test_bypass_keeps_model_warm(low_cpu_model); }) &&
           passed;
  passed = run_test("model switch fade and ownership",
                    [&] { test_model_handoff(fixtures); }) &&
           passed;
  passed = run_test("failure during a model handoff",
                    [&] { test_failure_during_handoff(fixtures); }) &&
           passed;
  passed = run_test("model reselection after overload",
                    [&] { test_paused_model_reselection(fixtures); }) &&
           passed;
  passed = run_test("continuous cold starts",
                    [&] {
                      test_cold_handoff_cadence(fixtures);
                      for (auto rate : {44100u, 48000u, 96000u})
                        for (bool bypass : {false, true})
                          test_cold_handoff(fixtures, rate, bypass);
                    }) &&
           passed;
  passed = run_test("variable packets and aligned bypass",
                    [&] { test_variable_packets_and_bypass(quality_model); }) &&
           passed;
  // The long bypass streams need the bundled models' frame, hop and delay.
  // Inverting the delayed spectrum makes any wet audio leaking through audible.
  const auto inverted = (fixtures / "valid_delayed_negation.onnx").string();
  passed = run_test("packet size transitions",
                    [&] { test_packet_size_transitions(inverted); }) && passed;
  passed = run_test("jittered packet size transitions",
                    [&] { test_jittered_packet_size_transitions(inverted); }) &&
           passed;
  passed = run_test("packet size transitions with clock jitter",
                    [&] {
                      test_packet_size_transitions_with_clock_jitter(fixtures);
                    }) &&
           passed;
  passed = run_test("delayed model lane and timestamp alignment",
                    [&] { test_model_delay_alignment(fixtures); }) && passed;
  passed = run_test("DPDFNet8 output delay",
                    [&] { test_bundled_model_delay(quality_model); }) && passed;
  passed = run_test("DPDFNet2 output delay",
                    [&] { test_bundled_model_delay(low_cpu_model); }) && passed;
  passed =
      run_test("channel and timestamp resets",
               [&] { test_channel_and_timestamp_resets(low_cpu_model); }) &&
      passed;
  passed = run_test("44.1 kHz resampling",
                    [&] { test_resampled_stream(fixtures, 44100); }) &&
           passed;
  passed = run_test("96 kHz resampling",
                    [&] { test_resampled_stream(fixtures, 96000); }) &&
           passed;
  passed = run_test("44.1 kHz timestamp refresh",
                    [&] {
                      test_resampled_timestamp_refresh(low_cpu_model, 44100);
                    }) &&
           passed;
  passed = run_test("96 kHz timestamp refresh",
                    [&] {
                      test_resampled_timestamp_refresh(low_cpu_model, 96000);
                    }) &&
           passed;
  passed =
      run_test("format transition resampler invalidation",
               [&] {
                 test_format_transition_invalidates_resamplers(low_cpu_model);
               }) &&
      passed;
  passed =
      run_test("resampled model replacement",
               [&] {
                 test_resampled_model_replacement(quality_model, low_cpu_model);
               }) &&
      passed;
  passed = run_test("DPDFNet8 signal integrity",
                    [&] { test_signal_integrity(quality_model); }) &&
           passed;
  passed = run_test("DPDFNet2 signal integrity",
                    [&] { test_signal_integrity(low_cpu_model); }) &&
           passed;
  passed = run_test("DPDFNet8 sound after digital silence",
                    [&] { test_sound_after_digital_silence(quality_model); }) &&
           passed;
  passed = run_test("DPDFNet2 sound after digital silence",
                    [&] { test_sound_after_digital_silence(low_cpu_model); }) &&
           passed;
  passed = run_test("processing circuit breaker",
                    [&] { test_circuit_breaker(fixtures); }) &&
           passed;
  passed = run_test("delayed failure opens the circuit",
                    [&] { test_delayed_failure_opens_circuit(fixtures); }) &&
           passed;
  passed = run_test("failure count recovery",
                    [&] { test_failure_count_recovery(fixtures); }) &&
           passed;
  passed = run_test("spaced failures open the circuit",
                    [&] { test_spaced_failures_open_circuit(fixtures); }) &&
           passed;
  passed = run_test("paused hops do not clear failures",
                    [&] {
                      test_paused_hops_do_not_clear_failures(fixtures);
                    }) &&
           passed;
  passed = run_test("recovery counts each hop",
                    [&] { test_recovery_counts_each_hop(fixtures); }) &&
           passed;
  passed = run_test("overload keeps failure history",
                    [&] { test_overload_keeps_failure_history(fixtures); }) &&
           passed;
  passed = run_test("output check on silent input",
                    [&] { test_output_check_on_silent_input(fixtures); }) &&
           passed;
  passed = run_test("output check allows delayed output",
                    [&] {
                      test_output_check_allows_delayed_output(fixtures);
                    }) &&
           passed;
  passed = run_test("runaway output opens the circuit",
                    [&] { test_runaway_output_opens_circuit(fixtures); }) &&
           passed;
  passed = run_test("DPDFNet8 output check on stress audio",
                    [&] {
                      test_output_check_passes_stress_audio(quality_model);
                    }) &&
           passed;
  passed = run_test("DPDFNet2 output check on stress audio",
                    [&] {
                      test_output_check_passes_stress_audio(low_cpu_model);
                    }) &&
           passed;
  passed = run_test("resampled failure refresh",
                    [&] { test_resampled_failure_refresh(fixtures); }) &&
           passed;
  return passed ? 0 : 1;
}

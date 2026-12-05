// SPDX-License-Identifier: GPL-2.0-or-later

// Runs a short speech excerpt through every model in a directory and compares
// each output with a reference made on x64. ONNX Runtime picks its kernels for
// the CPU it runs on, so CI runs this on x64, on Arm, and on an emulated Arm
// CPU with SME like Apple's M4, whose kernels once broke a release.

#include "../src/dpdfnet-model.hpp"
#include "../src/stft.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
// Runs on Arm, with or without SME, agree with x64 to about 1e-5. The ONNX
// Runtime fault that broke Macs with SME was 40% off or worse.
constexpr double MAX_RELATIVE_ERROR = 1e-3;
constexpr double MAX_SAMPLE_ERROR = 2e-3;
constexpr int SAMPLE_RATE = 48000;
const char *const SPEECH_FILE = "speech.s16le";

std::vector<char> read_file(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("could not open " + path.string());
  return std::vector<char>(std::istreambuf_iterator<char>(input), {});
}

// The excerpt is 16 kHz, 16-bit little-endian mono. It is interpolated onto
// the models' 48 kHz timeline the way tests/compare-bundled-models.py does.
std::vector<float> read_speech(const std::filesystem::path &path) {
  const std::vector<char> bytes = read_file(path);
  std::vector<int16_t> samples(bytes.size() / 2);
  for (size_t i = 0; i < samples.size(); ++i)
    samples[i] = static_cast<int16_t>(
        static_cast<uint8_t>(bytes[2 * i]) |
        static_cast<uint16_t>(static_cast<uint8_t>(bytes[2 * i + 1]) << 8));
  std::vector<float> audio;
  for (size_t i = 0; i + 1 < samples.size(); ++i) {
    const double left = samples[i];
    const double right = samples[i + 1];
    audio.push_back(static_cast<float>(left / 32768));
    audio.push_back(static_cast<float>((2 * left + right) / 98304));
    audio.push_back(static_cast<float>((left + 2 * right) / 98304));
  }
  return audio;
}

std::vector<float> read_f32(const std::filesystem::path &path) {
  const std::vector<char> bytes = read_file(path);
  std::vector<float> samples(bytes.size() / sizeof(float));
  std::copy(bytes.begin(), bytes.begin() + samples.size() * sizeof(float),
            reinterpret_cast<char *>(samples.data()));
  return samples;
}

std::vector<float> enhance(DpdfnetInference &model,
                           const std::vector<float> &input) {
  if (model.sample_rate() != SAMPLE_RATE)
    throw std::runtime_error(model.name() + " is not a 48 kHz model");
  StreamingStft stft(model.n_fft(), model.hop_size());
  const size_t window_size = static_cast<size_t>(model.n_fft());
  const size_t hop_size = static_cast<size_t>(model.hop_size());
  std::vector<float> frame(window_size);
  std::vector<float> hop;
  std::vector<float> output;
  for (size_t start = 0; start + window_size <= input.size();
       start += hop_size) {
    std::copy(input.begin() + start, input.begin() + start + window_size,
              frame.begin());
    stft.analysis(frame, model.input_spectrum());
    model.enhance();
    stft.synthesis(model.output_spectrum(), hop);
    output.insert(output.end(), hop.begin(), hop.end());
  }
  return output;
}
} // namespace

int main(int argc, char **argv) {
  const bool write = argc == 4 && std::string(argv[3]) == "--write";
  const bool ceva = argc == 4 && std::string(argv[3]) == "--ceva";
  if (argc != 3 && !write && !ceva) {
    std::cerr << "usage: dpdfnet-reference-check <models directory> "
                 "<reference directory> [--write|--ceva]\n";
    return 2;
  }

  try {
    if (ceva && !dpdfnet_ceva_available()) {
      std::cout << "Ceva inference unavailable on this CPU or build\n";
      return 77;
    }
    std::cout << "ONNX Runtime " << Ort::GetVersionString() << '\n';

    const std::filesystem::path references = argv[2];
    const std::vector<float> speech = read_speech(references / SPEECH_FILE);
    std::vector<std::filesystem::path> models;
    for (const auto &entry : std::filesystem::directory_iterator(argv[1])) {
      if (entry.path().extension() == ".onnx")
        models.push_back(entry.path());
    }
    std::sort(models.begin(), models.end());
    if (models.empty())
      throw std::runtime_error(std::string("no models in ") + argv[1]);

    bool all_match = true;
    for (const auto &model : models) {
      const std::string name = model.stem().string();
      const std::filesystem::path reference_path = references / (name + ".f32");
      auto backend = DpdfnetBackend::Onnx;
      if (ceva) {
        if (name == "dpdfnet2_48khz_hr")
          backend = DpdfnetBackend::Ceva2;
        else if (name == "dpdfnet8_48khz_hr")
          backend = DpdfnetBackend::Ceva8;
        else
          throw std::runtime_error("no Ceva model for " + name);
      }
      const auto inference = create_dpdfnet_model(model, backend);
      const std::vector<float> output = enhance(*inference, speech);
      if (write) {
        std::ofstream file(reference_path, std::ios::binary);
        file.write(reinterpret_cast<const char *>(output.data()),
                   static_cast<std::streamsize>(output.size() * sizeof(float)));
        if (!file)
          throw std::runtime_error("could not write " +
                                   reference_path.string());
        std::cout << name << ": wrote " << output.size() << " samples\n";
        continue;
      }

      const std::vector<float> reference = read_f32(reference_path);
      if (reference.size() != output.size() || reference.empty())
        throw std::runtime_error(
            name + ": the reference has " + std::to_string(reference.size()) +
            " samples, the output " + std::to_string(output.size()));
      bool finite = true;
      double error_energy = 0.0;
      double reference_energy = 0.0;
      double correlation = 0.0;
      double sample_error = 0.0;
      for (size_t i = 0; i < output.size(); ++i) {
        finite = finite && std::isfinite(output[i]);
        const double error = static_cast<double>(output[i]) - reference[i];
        error_energy += error * error;
        reference_energy += static_cast<double>(reference[i]) * reference[i];
        correlation += static_cast<double>(output[i]) * reference[i];
        sample_error = std::max(sample_error, std::fabs(error));
      }
      if (ceva) {
        // Quantized inference changes the waveform slightly. Check its level
        // and SI-SDR against the FP32 output on the same speech and timeline.
        const double scale = correlation / reference_energy;
        double residual = 0.0;
        for (size_t i = 0; i < output.size(); ++i) {
          const double difference = output[i] - scale * reference[i];
          residual += difference * difference;
        }
        const double si_sdr =
            10 * std::log10(scale * scale * reference_energy / residual);
        const bool match =
            finite && std::abs(scale - 1.0) <= 0.03 && si_sdr >= 30.0;
        all_match = all_match && match;
        std::cout << name << ": Ceva vs FP32 speech SI-SDR " << si_sdr
                  << " dB, scale " << scale << (match ? " PASS\n" : " FAIL\n");
        continue;
      }
      const double relative_error = std::sqrt(error_energy / reference_energy);
      const bool match = finite && relative_error <= MAX_RELATIVE_ERROR &&
                         sample_error <= MAX_SAMPLE_ERROR;
      all_match = all_match && match;
      char line[256];
      std::snprintf(line, sizeof(line),
                    "%s: relative error %.2g (limit %.0e), largest sample "
                    "error %.2g (limit %.0e)%s: %s",
                    name.c_str(), relative_error, MAX_RELATIVE_ERROR,
                    sample_error, MAX_SAMPLE_ERROR,
                    finite ? "" : ", non-finite output",
                    match ? "matches" : "DIFFERS");
      std::cout << line << '\n';
    }
    if (write)
      return 0;
    std::cout << (all_match ? "PASS" : "FAIL") << ": "
              << (ceva ? "Ceva speech comparison" : "x64 waveform comparison")
              << '\n';
    return all_match ? 0 : 1;
  } catch (const std::exception &ex) {
    std::cerr << "error: " << ex.what() << '\n';
    return 1;
  }
}

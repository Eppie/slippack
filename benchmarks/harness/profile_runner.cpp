// Single-worker encode or decode loop for profilers. Inputs load into RAM
// first; when PERF_CTL_FIFO and PERF_ACK_FIFO name the FIFOs given to
// `perf record|stat -D -1 --control fifo:CTL,ACK`, counting covers only the
// timed loop.
//
//   profile_runner write MANIFEST DIRECTORY [LEVEL]  one archive per replay
//   profile_runner encode MANIFEST [REPEATS] [LEVEL]  replays to archives
//   profile_runner decode MANIFEST [REPEATS]          archives to replays
#include "../../archive.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace slippack;

static Bytes load(const std::string &path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    throw Error("cannot read " + path);
  }
  Bytes bytes(size_t(file.tellg()), uninitialized);
  file.seekg(0);
  file.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(bytes.size()));
  return bytes;
}

static void save(const std::string &path, View bytes) {
  std::ofstream file(path, std::ios::binary);
  file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
  if (!file) {
    throw Error("cannot write " + path);
  }
}

// Sends one perf control command and waits for its acknowledgement.
static void perf_control(const char *command) {
  static int control = -1, acknowledge = -1;
  const char *control_path = std::getenv("PERF_CTL_FIFO");
  const char *acknowledge_path = std::getenv("PERF_ACK_FIFO");
  if (!control_path || !acknowledge_path) {
    return;
  }
  if (control < 0) {
    control = open(control_path, O_WRONLY);
    acknowledge = open(acknowledge_path, O_RDONLY);
    if (control < 0 || acknowledge < 0) {
      throw Error("cannot open perf control FIFOs");
    }
  }
  char reply[8];
  if (write(control, command, std::strlen(command)) < 0 || read(acknowledge, reply, 5) != 5) {
    throw Error("perf control failed");
  }
}

int main(int argc, char **argv) try {
  if (argc < 3) {
    std::fprintf(stderr, "usage: profile_runner write|encode|decode MANIFEST [...]\n");
    return 2;
  }
  std::string mode = argv[1];
  List<std::string> paths;
  {
    std::ifstream manifest(argv[2]);
    for (std::string line; std::getline(manifest, line);) {
      if (!line.empty()) {
        paths.push_back(line);
      }
    }
  }
  List<Bytes> inputs;
  uint64_t total = 0;
  for (const auto &path : paths) {
    inputs.push_back(load(path));
    total += inputs.back().size();
  }
  auto encode = [&](size_t i, int level) {
    ArchiveInput file{std::filesystem::path(paths[i]).filename().string(),
                      [&, i] { return inputs[i]; }};
    EncodeOptions options;
    options.level = level;
    return encode_archive(std::span(&file, 1), options).bytes;
  };
  using Clock = std::chrono::steady_clock;
  if (mode == "write") {
    if (argc < 4) {
      throw Error("write needs an output directory");
    }
    int level = argc > 4 ? std::atoi(argv[4]) : 3;
    for (size_t i = 0; i < inputs.size(); ++i) {
      save(std::string(argv[3]) + "/" + std::to_string(i) + ".slpc", encode(i, level));
    }
    return 0;
  }
  int repeats = argc > 3 ? std::atoi(argv[3]) : 1;
  if (mode == "encode") {
    int level = argc > 4 ? std::atoi(argv[4]) : 3;
    perf_control("enable\n");
    for (int repeat = 0; repeat < repeats; ++repeat) {
      auto start = Clock::now();
      size_t packed = 0;
      for (size_t i = 0; i < inputs.size(); ++i) {
        packed += encode(i, level).size();
      }
      double seconds = std::chrono::duration<double>(Clock::now() - start).count();
      std::fprintf(stderr, "encode %d: %.3f s, %.1f MB/s, %zu packed bytes\n", repeat, seconds,
                   double(total) / seconds / 1e6, packed);
    }
    perf_control("disable\n");
  } else if (mode == "decode") {
    perf_control("enable\n");
    for (int repeat = 0; repeat < repeats; ++repeat) {
      auto start = Clock::now();
      uint64_t restored = 0;
      for (const auto &archive : inputs) {
        decode_archive(archive, {}, [&](DecodedFile file) { restored += file.bytes.size(); });
      }
      double seconds = std::chrono::duration<double>(Clock::now() - start).count();
      std::fprintf(stderr, "decode %d: %.3f s, %.1f MB/s of original bytes\n", repeat, seconds,
                   double(restored) / seconds / 1e6);
    }
    perf_control("disable\n");
  } else {
    throw Error("unknown mode " + mode);
  }
  return 0;
} catch (const std::exception &error) {
  std::fprintf(stderr, "profile_runner: %s\n", error.what());
  return 1;
}

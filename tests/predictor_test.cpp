#include "../slp.h"
#include <map>
#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <random>
using namespace slippack;

static size_t checks = 0;
static void check(bool ok, const char *why) {
  if (!ok) {
    fprintf(stderr, "predictor test: %s\n", why);
    abort();
  }
  ++checks;
}
static void word(uint8_t *p, uint32_t n) {
  p[0] = uint8_t(n >> 24);
  p[1] = uint8_t(n >> 16);
  p[2] = uint8_t(n >> 8);
  p[3] = uint8_t(n);
}
// Preserve the original floating-point mapping as an independent oracle.
static uint32_t integer_grid_reference(uint32_t value) {
  if (value <= 8192) {
    int n = int(value >> 1) ^ -int(value & 1);
    float f = float(n);
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
  }
  uint32_t magnitude = value & 0x7fffffffu;
  if (magnitude > 0x45800000u) {
    return value;
  }
  float f;
  memcpy(&f, &magnitude, 4);
  unsigned n = unsigned(f);
  float g = float(n);
  uint32_t u;
  memcpy(&u, &g, 4);
  return u == magnitude && magnitude ? n * 2 - (value >> 31) : value;
}
static unsigned key(const uint8_t *p) {
  return unsigned(p[4]) * 256 + p[5];
}
static size_t check_probe_pairs() {

  std::mt19937 rng(526123);
  size_t checks = 0;
  for (unsigned a : {0u, 1u, 2u, 17u, 129u, 257u}) {
    for (unsigned b : {0u, 1u, 2u, 17u, 128u, 1024u}) {
      Bytes pre(size_t(a) * 66), post(size_t(b) * 84);
      for (auto &v : pre) {
        v = uint8_t(rng());
      }
      for (auto &v : post) {
        v = uint8_t(rng());
      }
      const uint16_t keys[]{0, 1, 257, 65535, 0x1100};
      for (unsigned i = 0; i < a; ++i) {
        auto *p = pre.data() + size_t(i) * 66;
        unsigned k = keys[rng() % 5];
        p[4] = k >> 8;
        p[5] = k;
        if (i % 3) {
          std::memset(p + kPreA, uint8_t(k * 17), kLenA);
        }
      }
      for (unsigned i = 0; i < b; ++i) {
        auto *p = post.data() + size_t(i) * 84;
        unsigned k = keys[rng() % 3];
        p[4] = k >> 8;
        p[5] = k;
        if (i % 5) {
          std::memset(p + kPostA, uint8_t(k * 17), kLenA);
        }
      }
      auto original = pre, original_post = post;
      for (unsigned limit : {0u, 1u, 2u, 17u, 128u, 512u}) {
        std::map<unsigned, unsigned> seen;
        uint32_t pairs = 0, hits = 0;
        for (unsigned i = 0; i < std::min(a, limit); ++i) {
          auto *p = pre.data() + size_t(i) * 66;
          unsigned k = key(p), ordinal = seen[k]++;
          if (!ordinal) {
            continue;
          }
          unsigned at = 0;
          for (unsigned j = 0; j < b; ++j) {
            auto *q = post.data() + size_t(j) * 84;
            if (key(q) != k) {
              continue;
            }
            if (++at == ordinal) {
              ++pairs;
              hits += std::memcmp(p + kPreA, q + kPostA, kLenA) == 0;
              break;
            }
          }
        }
        for (unsigned repeat = 0; repeat < 2; ++repeat) {
          uint32_t actual_pairs = UINT32_MAX;
          auto actual =
              cross_pred_xor(pre.data(), a, 66, post.data(), b, 84, true, limit, &actual_pairs);
          require(actual == hits && actual_pairs == pairs, "probe pairing oracle");
          require(pre == original && post == original_post, "probe mutated records");
          ++checks;
          cross_pred_xor(pre.data(), a, 66, post.data(), b, 84, false, 0, nullptr);
          cross_pred_xor(pre.data(), a, 66, post.data(), b, 84, false, 0, nullptr);
          require(pre == original && post == original_post, "prediction restore/static cleanup");
          ++checks;
        }
      }
    }
  }
  return checks;
}
// Store a stream group by group, as parse_slp does for splittable streams.
static EventStream grouped_copy(const EventStream &st) {
  EventStream out;
  out.cmd = st.cmd;
  out.recSize = st.recSize;
  out.count = st.count;
  std::map<unsigned, unsigned> groupOf;
  for (uint32_t i = 0; i < st.count; ++i) {
    unsigned k = key(st.records.data() + size_t(i) * st.recSize);
    auto [it, fresh] = groupOf.emplace(k, unsigned(out.keys.size()));
    if (fresh) {
      out.keys.push_back(uint16_t(k));
      out.groupCounts.push_back(0);
    }
    ++out.groupCounts[it->second];
    out.selector.put_u8(uint8_t(it->second));
  }
  for (unsigned g = 0; g < out.keys.size(); ++g) {
    for (uint32_t i = 0; i < st.count; ++i) {
      if (out.selector[i] == g) {
        out.records.put_bytes(st.records.data() + size_t(i) * st.recSize, st.recSize);
      }
    }
  }
  return out;
}
// The grouped layout of event-order records, for comparing results.
static Bytes regroup(const EventStream &layout, const Bytes &eventOrder) {
  EventStream st;
  st.recSize = layout.recSize;
  st.count = layout.count;
  st.records.put_bytes(eventOrder.data(), eventOrder.size());
  return layout.grouped() ? Bytes(grouped_copy(st).records) : Bytes(st.records);
}

static size_t check_grouped_streams() {
  std::mt19937 rng(7351);
  size_t checks = 0, folded = 0;
  const uint16_t keys[]{0, 1, 257, 65535, 0x1100, 42};
  for (unsigned a : {2u, 3u, 40u, 300u}) {
    for (unsigned b : {1u, 2u, 39u, 301u}) {
      EventStream pre, post;
      pre.cmd = 0x37;
      pre.recSize = 66;
      pre.count = a;
      post.cmd = 0x38;
      post.recSize = 84;
      post.count = b;
      uint32_t seed = uint32_t(rng());
      for (unsigned i = 0; i < a; ++i) {
        uint8_t record[66];
        for (auto &v : record) {
          v = uint8_t(rng());
        }
        unsigned k = keys[rng() % 6];
        record[4] = uint8_t(k >> 8);
        record[5] = uint8_t(k);
        if (i % 4) {
          std::memset(record + kPreA, uint8_t(k * 13), kLenA);
        }
        seed = rng() % 9 ? lcg_advance(seed, rng() % 3) : uint32_t(rng());
        word(record + 6, seed);
        pre.records.put_bytes(record, sizeof(record));
      }
      for (unsigned i = 0; i < b; ++i) {
        uint8_t record[84];
        for (auto &v : record) {
          v = uint8_t(rng());
        }
        unsigned k = keys[rng() % 4];
        record[4] = uint8_t(k >> 8);
        record[5] = uint8_t(k);
        if (i % 3) {
          std::memset(record + kPostA, uint8_t(k * 13), kLenA);
        }
        post.records.put_bytes(record, sizeof(record));
      }
      for (unsigned layout = 0; layout < 4; ++layout) {
        EventStream p = layout & 1 ? grouped_copy(pre) : pre;
        EventStream q = layout & 2 ? grouped_copy(post) : post;
        for (unsigned limit : {1u, 17u, 128u}) {
          uint32_t pairs = UINT32_MAX, expected_pairs = UINT32_MAX;
          Bytes before = Bytes(p.records);
          uint32_t hits = cross_pred_streams(p, q, true, limit, &pairs);
          uint32_t expected = cross_pred_xor(pre.records.data(), a, 66, post.records.data(), b, 84,
                                             true, limit, &expected_pairs);
          check(hits == expected && pairs == expected_pairs, "grouped probe matches");
          check(Bytes(p.records) == before, "grouped probe leaves records");
        }
        Bytes reference = Bytes(pre.records);
        cross_pred_xor(reference.data(), a, 66, post.records.data(), b, 84, false, 0, nullptr);
        cross_pred_streams(p, q, false, 0, nullptr);
        check(Bytes(p.records) == regroup(p, reference), "grouped prediction matches");
        check(Bytes(q.records) ==
                  (layout & 2 ? Bytes(grouped_copy(post).records) : Bytes(post.records)),
              "prediction leaves post-frames");
      }
      // Seeds: distances in event order, emitted group by group, bytes zeroed.
      EventStream g = grouped_copy(pre);
      Buf seeds;
      if (fold_seeds(g, 6, seeds)) {
        Buf expected;
        Bytes zeroed = Bytes(pre.records);
        Buffer<uint32_t> steps(a), raw(a);
        for (unsigned i = 0; i < a; ++i) {
          raw[i] = be32(pre.records.data() + size_t(i) * 66 + 6);
          steps[i] = i ? lcg_distance(raw[i - 1], raw[i]) : UINT32_MAX;
          std::memset(zeroed.data() + size_t(i) * 66 + 6, 0, 4);
        }
        for (unsigned group = 0; group < g.keys.size(); ++group) {
          for (unsigned i = 0; i < a; ++i) {
            if (g.selector[i] != group) {
              continue;
            }
            if (steps[i] == UINT32_MAX) {
              varint(expected, kSeedException);
              expected.put_u32(raw[i]);
            } else {
              varint(expected, steps[i]);
            }
          }
        }
        check(seeds == expected, "grouped seed stream");
        ++folded;
        check(Bytes(g.records) == regroup(g, zeroed), "grouped seeds zeroed");
      }
      checks += 8;
    }
  }
  check(folded >= 8, "grouped seed folding exercised");
  return checks;
}

int main() {
  std::fesetround(FE_TONEAREST);
  checks += check_grouped_streams();
  std::mt19937 random(821251);
  // Establish that the low-bit phase table covers the entire cycle once.
  uint32_t state = 0;
  std::array<bool, 8192> seen{};
  for (unsigned k = 0; k < 8192; ++k) {
    check(!seen[state & 8191], "repeated low-bit state");
    seen[state & 8191] = true;
    check(lcg_tables().phase[state & 8191] == k, "LCG phase");
    state = lcg_next(state);
  }
  check((state & 8191) == 0, "LCG low-bit period");
  // Use the original scalar stepper as an independent oracle, including
  // the cap, states beyond the cap, and full-state aliases of low bits.
  for (unsigned trial = 0; trial < 128; ++trial) {
    uint32_t start = random(), scalar = start;
    for (unsigned k = 0; k <= 8192; ++k) {
      if (k <= kSeedCap) {
        check(lcg_advance(start, k) == scalar, "LCG jump");
        check(lcg_distance(start, scalar) == k, "LCG bounded distance");
        check(lcg_distance(start, scalar ^ (1u << 13)) == UINT32_MAX, "LCG alias accepted");
      } else {
        check(lcg_distance(start, scalar) == UINT32_MAX, "LCG out-of-window distance");
      }
      scalar = lcg_next(scalar);
    }
  }
  for (unsigned trial = 0; trial < 4096; ++trial) {
    uint32_t a = random(), b = random(), scalar = a, expected = UINT32_MAX;
    for (unsigned k = 0; k <= kSeedCap; ++k) {
      if (scalar == b) {
        expected = k;
        break;
      }
      scalar = lcg_next(scalar);
    }
    check(lcg_distance(a, b) == expected, "LCG random pair");
  }
  for (uint32_t value = 0; value < 100000; ++value) {
    uint32_t bits = value < 8193 ? value : random();
    check(integer_grid(bits) == integer_grid_reference(bits), "integer mapping oracle");
    check(integer_grid(integer_grid(bits)) == bits, "integer permutation");
    check(controller_grid(controller_grid(bits)) == bits, "controller permutation");
  }
  for (int i = -4100; i <= 4100; ++i) {
    float f = float(i);
    uint32_t bits;
    memcpy(&bits, &f, 4);
    for (uint32_t near : {bits - 1, bits, bits + 1}) {
      check(integer_grid(near) == integer_grid_reference(near), "integer boundary oracle");
    }
  }
  const uint32_t special[] = {0,          0x80000000, 0x7f800000, 0xff800000, 0x7fc01234,
                              0xffc05678, 0x7f801234, 0x00000001, 0x7f7fffff, 0xffffffff};
  for (unsigned size :
       {28u, 29u, 51u, 59u, 63u, 64u, 65u, 66u, 67u, 68u, 71u, 72u, 76u, 84u, 100u}) {
    for (unsigned count : {0u, 1u, 2u, 17u, 257u}) {
      Buf original;
      original.resize(size_t(size) * count);
      for (auto &b : original) {
        b = uint8_t(random());
      }
      for (unsigned i = 0; i < count; ++i) {
        for (unsigned offset : {9u, 13u, 17u, 21u, 25u, 33u, 52u, 56u, 60u, 64u, 68u}) {
          if (offset + 4 <= size && i % 2 == 0) {
            word(original.data() + size_t(i) * size + offset,
                 special[(i + offset) % std::size(special)]);
          }
        }
      }
      auto records = original;
      motion_predict(records.data(), count, size, false);
      if (size >= 29 && size < 72) {
        // Independent oracle: extrapolate from three original positions,
        // rather than keeping the implementation's velocity/acceleration.
        float positions[2][3] = {};
        for (unsigned i = 0; i < count; ++i) {
          for (unsigned j = 0; j < 2; ++j) {
            auto &h = positions[j];
            volatile float v0 = h[0] - h[1], v1 = h[1] - h[2];
            volatile float acceleration = v0 - v1;
            volatile float velocity = v0 + acceleration;
            volatile float next = h[0] + velocity;
            float prediction = std::isfinite(next) ? next : 0.f;
            uint32_t bits;
            memcpy(&bits, &prediction, 4);
            size_t offset = size_t(i) * size + 9 + 4 * j;
            uint32_t actual = be32(original.data() + offset), delta = actual - bits;
            check(be32(records.data() + offset) == ((delta << 1) ^ (0u - (delta >> 31))),
                  "quadratic scalar oracle");
            h[2] = h[1];
            h[1] = h[0];
            memcpy(&h[0], &actual, 4);
          }
        }
      }
      if (size >= 29) {
        for (unsigned offset : {21u, 25u, 60u, 64u}) {
          if (offset + 4 > size) {
            continue;
          }
          uint32_t previous = 0, older = 0;
          for (unsigned i = 0; i < count; ++i) {
            uint32_t prediction = previous;
            if (offset >= 60) {
              float x, y;
              memcpy(&x, &previous, 4);
              memcpy(&y, &older, 4);
              volatile float delta = x - y;
              volatile float next = x + delta;
              float safe = std::isfinite(next) ? next : 0.f;
              memcpy(&prediction, &safe, 4);
            }
            size_t at = size_t(i) * size + offset;
            uint32_t actual = be32(original.data() + at), delta = actual - prediction;
            check(be32(records.data() + at) == ((delta << 1) ^ (0u - (delta >> 31))),
                  "field scalar oracle");
            older = previous;
            previous = actual;
          }
        }
      }
      if (size >= 72) {
        float previous[2] = {};
        for (unsigned i = 0; i < count; ++i) {
          const auto *source = original.data() + size_t(i) * size;
          for (unsigned j = 0; j < 2; ++j) {
            volatile float speed = read_float(source + (j ? 56 : (source[46] ? 52 : 68))) +
                                   read_float(source + 60 + 4 * j);
            volatile float next = previous[j] + speed;
            float prediction = std::isfinite(next) ? next : 0.f;
            uint32_t bits;
            memcpy(&bits, &prediction, 4);
            uint32_t actual = be32(source + 9 + 4 * j), delta = actual - bits;
            check(be32(records.data() + size_t(i) * size + 9 + 4 * j) ==
                      ((delta << 1) ^ (0u - (delta >> 31))),
                  "velocity scalar oracle");
            memcpy(&previous[j], &actual, 4);
          }
        }
      }
      if (size < 29u) {
        check(records == original, "predictor eligibility");
      }
      motion_predict(records.data(), count, size, true);
      check(records == original, "numeric predictor roundtrip");
      input_predict(records.data(), count, size, false);

      input_predict(records.data(), count, size, true);
      check(records == original, "input predictor roundtrip");
    }
  }

  checks += check_probe_pairs();
  printf("predictors: %zu checks passed\n", checks);
}

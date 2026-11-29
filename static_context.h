#pragma once
#include "codec_types.h"

namespace slippack_custom {
// Included inside slippack_custom. Static byte-context trees keep decoding to one
// table lookup per byte; only useful splits (including table cost) are stored.
struct ContextTree {
  std::array<uint32_t, 256> hist{};
  unsigned begin = 0, end = 256;
  double cost = 0;
};
inline double count_entropy(uint32_t n) {
  static const auto table = []() {
    std::array<double, 65536> t{};
    for (unsigned i = 1; i < t.size(); ++i) {
      t[i] = double(i) * std::log2(double(i));
    }
    return t;
  }();
  return n < table.size() ? table[n] : double(n) * std::log2(double(n));
}
// Estimate header bits for alphabet IDs/bitmap and the remaining frequencies.
inline double compact_model_cost(unsigned used) {
  static const auto table = [] {
    std::array<double, 257> costs{};
    for (unsigned n = 0; n <= 256; ++n) {
      costs[n] =
          16 + std::min(8u * n, 256u) + (n > 1 ? (n - 1) * (14.0 - std::log2(double(n))) : 0);
    }
    return costs;
  }();
  return table[used];
}
inline double context_cost(const std::array<uint32_t, 256> &h) {
  double c = 0;
  uint32_t n = 0, used = 0;
  for (auto x : h) {
    if (x) {
      n += x;
      c -= count_entropy(x);
      ++used;
    }
  }
  if (n) {
    c += count_entropy(n);
  }
  return c + compact_model_cost(used);
}
inline Bytes context_encode(View input, View contexts) {
  require(contexts.empty() || contexts.size() == input.size(), "context input shape");
  if (!contexts.empty()) {
    std::array<std::array<uint32_t, 256>, ProfileCount> hist{};
    std::array<uint32_t, 256> merged{};
    for (size_t i = 0; i < input.size(); ++i) {
      require(contexts[i] < ProfileCount, "context profile");
      ++hist[contexts[i]][input[i]];
      ++merged[input[i]];
    }
    double separate = 0;
    for (auto &h : hist) {
      separate += context_cost(h);
    }
    if (separate >= context_cost(merged)) {
      contexts = {};
    }
  }
  const unsigned nc = contexts.empty() ? 1 : ProfileCount;
  std::array<unsigned, ProfileCount> ids{}, counts{};
  if (contexts.empty()) {
    counts[0] = input.size();
  } else {
    for (auto c : contexts) {
      ++counts[c];
    }
  }
  unsigned active = 0;
  for (unsigned c = 0; c < nc; ++c) {
    if (counts[c]) {
      ids[c] = active++;
    }
  }
  // Only these boundaries are candidates for tree splits. Aggregate history
  // directly into their intervals instead of constructing 256 histograms.
  constexpr unsigned edges[] = {0,   1,   2,   4,   8,   16,  32,  64,  96, 128,
                                160, 192, 224, 240, 248, 252, 254, 255, 256};
  constexpr unsigned bins = std::size(edges) - 1;
  static const auto bucket = [=] {
    std::array<uint8_t, 256> out{};
    for (unsigned b = 0; b < bins; ++b) {
      for (unsigned p = edges[b]; p < edges[b + 1]; ++p) {
        out[p] = uint8_t(b);
      }
    }
    return out;
  }();
  Scratch<std::array<uint32_t, 256>> h(active * bins);
  std::fill(h.data.begin(), h.data.end(), std::array<uint32_t, 256>{});
  Buffer<uint32_t> prior_counts(active * bins, 0);
  uint8_t previous = 0, pc = 255;
  for (size_t i = 0; i < input.size(); ++i) {
    unsigned c = contexts.empty() ? 0 : contexts[i];
    if (c != pc) {
      previous = 0;
      pc = c;
    }
    h[ids[c] * bins + bucket[previous]][input[i]]++;
    prior_counts[ids[c] * bins + bucket[previous]]++;
    previous = input[i];
  }
  Buffer<Model> models;
  Buffer<uint16_t> map(nc * 256);
  Bytes out{uint8_t(nc)};
  for (unsigned c = 0; c < nc; ++c) {
    // Unused semantic classes need only the implicit constant-zero tree.
    if (nc > 1 && !counts[c]) {
      out.push_back(0);
      continue;
    }
    ContextTree root;
    root.end = bins;
    if (counts[c]) {
      for (unsigned b = 0; b < 256; ++b) {
        uint32_t total = 0;
        for (unsigned p = 0; p < bins; ++p) {
          total += h[ids[c] * bins + p][b];
        }
        root.hist[b] = total;
      }
    }
    root.cost = context_cost(root.hist);
    Buffer<ContextTree> leaves{root};
    for (size_t k = 0; counts[c] && k < leaves.size() && leaves.size() < 16; ++k) {
      if (leaves[k].end == leaves[k].begin + 1) {
        continue;
      }
      auto cur = leaves[k];
      double saving = 0;
      unsigned split = 0;
      ContextTree left, right, bestleft, bestright;
      right = cur;
      left.begin = cur.begin;
      // Update entropy sums only for symbols moved across this split.
      uint32_t ln = 0, rn = 0, lu = 0, ru = 0;
      double le = 0, re = 0;
      for (auto v : cur.hist) {
        rn += v;
        ru += v != 0;
        re += count_entropy(v);
      }

      for (unsigned p = cur.begin; p + 1 < cur.end; ++p) {
        if (!prior_counts[ids[c] * bins + p]) {
          continue;
        }
        for (unsigned b = 0; b < 256; ++b) {
          uint32_t v = h[ids[c] * bins + p][b];
          if (!v) {
            continue;
          }
          auto &l = left.hist[b];
          auto &r = right.hist[b];
          lu += l == 0;
          le += count_entropy(l + v) - count_entropy(l);
          re += count_entropy(r - v) - count_entropy(r);
          l += v;
          r -= v;
          ru -= r == 0;
          ln += v;
          rn -= v;
        }
        unsigned s = p + 1;
        double lc = count_entropy(ln) - le + compact_model_cost(lu),
               rc = count_entropy(rn) - re + compact_model_cost(ru), gain = cur.cost - lc - rc;
        if (gain > saving + 1e-9) {
          saving = gain;
          split = s;
          bestleft = left;
          bestright = right;
          bestleft.cost = lc;
          bestright.cost = rc;
        }
      }
      if (split && leaves.size() < 16) {
        bestleft.end = split;
        bestright.begin = split;
        leaves[k] = bestleft;
        leaves.insert(leaves.begin() + k + 1, bestright);
        --k;
      }
    }
    out.push_back(uint8_t(leaves.size()));
    for (auto &leaf : leaves) {
      out.push_back(uint8_t(edges[leaf.end] - 1));
      Model m;
      m.hist = leaf.hist;
      m.normalize(EncoderBits);
      for (unsigned p = edges[leaf.begin]; p < edges[leaf.end]; ++p) {
        map[c * 256 + p] = uint16_t(models.size());
      }
      write_compact_model(out, m.freq, 1u << EncoderBits);
      models.push_back(m);
    }
  }
  uint32_t state[4] = {1u << 23, 1u << 23, 1u << 23, 1u << 23};
#if SLIPPACK_SSE2
  // A state is below 2^31; even frequency one needs at most two emitted
  // bytes. Fill reusable, uninitialized storage backward in final order,
  // avoiding per-byte vector growth checks and the final reverse copy.
  require(input.size() <= std::numeric_limits<size_t>::max() / 2, "context scratch size");
  const size_t capacity = input.size() * 2;
  Scratch<uint8_t> bytes(capacity);
  auto *end = capacity ? bytes.data.data() + capacity : bytes.data.data();
  auto *write = end;
#else
  Bytes bytes;
#endif
  for (size_t i = input.size(); i-- > 0;) {
    unsigned c = contexts.empty() ? 0 : contexts[i],
             prev = i && (contexts.empty() || contexts[i - 1] == c) ? input[i - 1] : 0;
    auto &m = models[map[c * 256 + prev]];
    uint32_t f = m.freq[input[i]], &x = state[i & 3];
    while (x >= ((1u << 23 >> EncoderBits) << 8) * f) {
#if SLIPPACK_SSE2
      *--write = uint8_t(x);
#else
      bytes.push_back(uint8_t(x));
#endif
      x >>= 8;
    }
    x = x / f * (1u << EncoderBits) + x % f + m.start[input[i]];
  }
  for (auto x : state) {
    u32(out, x);
  }
#if SLIPPACK_SSE2
  if (write != end) {
    out.insert(out.end(), write, end);
  }
#else
  out.insert(out.end(), bytes.rbegin(), bytes.rend());
#endif
  return out;
}
template <unsigned precision>
inline Bytes context_decode_precision(Reader &r, uint32_t n, View contexts,
                                      bool compact_models = false) {
  const unsigned scale = 1u << precision;
  unsigned nc = r.byte();
  require(nc == 1 || nc == ProfileCount, "context class count");
  require(nc == 1 || contexts.size() == n, "context dimensions");
  unsigned model_count = 0, zero_model = UINT32_MAX;
  Buffer<uint16_t> map(nc * 256);
  // One load supplies the symbol, frequency-minus-one, and CDF offset.
  // Each occupies 8/12/12 bits respectively.
  slippack::Buffer<uint32_t> lookup;
  for (unsigned c = 0; c < nc; ++c) {
    unsigned count = r.byte();
    if (!count) {
      require(precision == 10 && nc == ProfileCount, "context tree size");
      if (zero_model == UINT32_MAX) {
        zero_model = model_count++;
        size_t begin = lookup.size();
        lookup.resize(begin + scale, slippack::uninitialized);
        for (unsigned slot = 0; slot < scale; ++slot) {
          lookup[begin + slot] = ((scale - 1) << 20) | (slot << 8);
        }
      }
      std::fill_n(map.data() + c * 256, 256, uint16_t(zero_model));
      continue;
    }
    require(count <= 16, "context tree size");
    unsigned begin = 0;
    for (unsigned j = 0; j < count; ++j) {
      unsigned end = unsigned(r.byte()) + 1;
      require(end > begin, "context tree range");
      for (unsigned p = begin; p < end; ++p) {
        map[c * 256 + p] = uint16_t(model_count);
      }
      begin = end;
      std::array<uint16_t, 256> freq{};
      if (compact_models) {
        read_compact_model(r, freq, scale);
      } else {
        unsigned used = r.var();
        require(used && used <= 256, "context alphabet");
        for (unsigned k = 0; k < used; ++k) {
          unsigned b = r.byte(), f = r.var();
          require(f && f <= scale && !freq[b], "context frequency");
          freq[b] = uint16_t(f);
        }
      }
      unsigned sum = 0;
      size_t model_begin = lookup.size();
      lookup.resize(model_begin + scale, slippack::uninitialized);
      for (unsigned b = 0; b < 256; ++b) {
        size_t at = model_begin + sum;
        sum += freq[b];
        require(sum <= scale, "context sum");
        uint32_t base = b | ((uint32_t(freq[b]) - 1) << 20);
        for (unsigned j = 0; j < freq[b]; ++j) {
          lookup[at + j] = base | (j << 8);
        }
      }
      require(sum == scale, "context sum");
      ++model_count;
    }
    require(begin == 256, "context tree coverage");
  }
  uint32_t state[4];
  for (auto &x : state) {
    x = r.word();
    require(x >= (1u << 23) && x < (1u << 31), "context state");
  }
  Bytes out(n);
  auto emit = [&](size_t i, uint32_t entry) {
    uint32_t &x = state[i & 3];
    uint8_t symbol = uint8_t(entry);
    out[i] = symbol;
    x = ((entry >> 20) + 1) * (x >> precision) + ((entry >> 8) & (scale - 1));
    while (x < (1u << 23)) {
      x = (x << 8) | r.byte();
    }
    return symbol;
  };
  // A single model has no dependency on the previous decoded symbol.
  if (model_count == 1 && nc == 1) {
    for (size_t i = 0; i < n; ++i) {
      emit(i, lookup[state[i & 3] & (scale - 1)]);
    }
  } else if (nc == 1) {
    // Fetch the next model alongside the coding entry instead of following
    // a dependent map lookup. A byte side array avoids doubling table size.
    slippack::Bytes next_model(lookup.size(), slippack::uninitialized);
    // All slots in a symbol's CDF interval share its next-model ID.
    for (size_t at = 0; at < lookup.size();) {
      uint32_t entry = lookup[at];
      unsigned frequency = (entry >> 20) + 1;
      std::memset(next_model.data() + at, map[uint8_t(entry)], frequency);
      at += frequency;
    }
    unsigned base = unsigned(map[0]) * scale;
    for (size_t i = 0; i < n; ++i) {
      size_t at = base + (state[i & 3] & (scale - 1));
      uint32_t entry = lookup[at];
      base = unsigned(next_model[at]) * scale;
      emit(i, entry);
    }
  } else {
    uint8_t previous = 0, pc = 255;
    for (size_t i = 0; i < n; ++i) {
      unsigned c = contexts[i];
      require(c < nc, "context ID");
      if (c != pc) {
        previous = 0;
        pc = c;
      }
      unsigned model = map[c * 256 + previous];
      uint32_t entry = lookup[model * scale + (state[i & 3] & (scale - 1))];
      previous = emit(i, entry);
    }
  }
  for (auto x : state) {
    require(x == (1u << 23), "context terminal state");
  }
  return out;
}

inline Bytes context_decode(Reader &r, uint32_t n, View contexts, bool compact_models = false) {
  return context_decode_precision<12>(r, n, contexts, compact_models);
}

} // namespace slippack_custom

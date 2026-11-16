/* Copyright 2024 IOWarp - BSD 3-Clause License */
/**
 * Linear regression (ordinary least squares, normal equations) on cpu_vector.
 * Research/benchmark workload: see TASK.md in the experiment record. Rows of
 * dims+1 floats (features, then target) are generated INTO the vector, then
 * read back through it by several threads to accumulate X^T X and X^T y in
 * double; the system is solved by Gaussian elimination with partial pivoting
 * and a second pass reports the mean squared error.
 */
#include <clio_cte/core/core_client.h>
#include <clio_cte/cpu_vector/cpu_vector.h>
#include <clio_runtime/clio_runtime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace cv = clio::cte::cpu_vector;
using clio::run::u32;
using clio::run::u64;

namespace {

float Feat(unsigned long long r, unsigned long long c) {
  unsigned long long h = r * 6364136223846793005ull + c * 1442695040888963407ull;
  h ^= h >> 29;
  h *= 0x9E3779B97F4A7C15ull;
  h ^= h >> 32;
  return static_cast<float>(static_cast<unsigned>(h >> 40)) *
             (2.0f / 16777216.0f) - 1.0f;
}

float Elem(unsigned long long idx, unsigned dims) {
  const unsigned long long row = idx / (dims + 1), col = idx % (dims + 1);
  if (col < dims) return Feat(row, col);
  float y = 0.5f;
  for (unsigned j = 0; j < dims; ++j) y += (0.25f * (j + 1)) * Feat(row, j);
  return y + 0.01f * Feat(row, dims + 1000);
}

struct Args {
  u64 data_mb = 64;
  unsigned dims = 16;
  u64 cache_mb = 128;
  unsigned threads = 0;
};

Args Parse(int argc, char **argv) {
  Args a;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string f = argv[i];
    const char *v = argv[i + 1];
    if (f == "--data-mb") a.data_mb = std::strtoull(v, nullptr, 10);
    else if (f == "--dims") a.dims = static_cast<unsigned>(std::atoi(v));
    else if (f == "--cache-mb") a.cache_mb = std::strtoull(v, nullptr, 10);
    else if (f == "--threads") a.threads = static_cast<unsigned>(std::atoi(v));
    else { std::fprintf(stderr, "unknown flag %s\n", f.c_str()); std::exit(2); }
  }
  if (a.threads == 0) a.threads = std::max(1u, std::thread::hardware_concurrency());
  return a;
}

std::string WriteConfig(u64 data_mb) {
  const char *d = clio::run::env::GetCompat("TEST_DATA_DIR");
  const std::string path =
      std::string((d && *d) ? d : "/tmp") + "/linreg_cpu_config.yaml";
  std::ofstream f(path);
  f << "networking:\n  port: 9463\n"
       "runtime:\n  num_threads: 4\n  queue_depth: 1024\n"
       "compose:\n  - mod_name: clio_cte_core\n    pool_name: clio_cte\n"
       "    pool_query: local\n    pool_id: 512.0\n    storage:\n"
       "      - path: \"ram::linreg_cpu_dram\"\n        bdev_type: \"ram\"\n"
       "        capacity_limit: \"" << (data_mb * 2 + 64) << "MB\"\n        score: 1.0\n"
       "    dpe:\n      dpe_type: \"max_bw\"\n";
  return path;
}

template <typename Fn>
void ParallelPages(unsigned threads, u64 np, Fn fn) {
  std::atomic<u64> next{0};
  std::atomic<int> failed{0};
  std::vector<std::thread> ts;
  for (unsigned t = 0; t < threads; ++t) {
    ts.emplace_back([&, t] {
      try {
        for (u64 pg; (pg = next.fetch_add(1)) < np;) fn(t, pg);
      } catch (const std::exception &e) {
        std::fprintf(stderr, "thread %u: %s\n", t, e.what());
        failed.store(1);
      }
    });
  }
  for (auto &th : ts) th.join();
  if (failed.load()) std::exit(1);
}

}  // namespace

int main(int argc, char **argv) {
  const Args a = Parse(argc, argv);
  const unsigned n = a.dims + 1;
  const u64 row_elems = n;
  const u64 rows = a.data_mb * 1048576ull / (4ull * row_elems);
  const u64 total = rows * row_elems;
  const u64 row_bytes = 4ull * row_elems;
  const u64 page_bytes = std::max<u64>(row_bytes, (65536 / row_bytes) * row_bytes);
  const u64 frames = std::max<u64>(a.cache_mb * 1048576ull / page_bytes, 2ull * a.threads);
  const u32 set_size = 8;
  const u32 nsets = static_cast<u32>((frames + set_size - 1) / set_size);
  const u32 capacity = static_cast<u32>(frames);

  ctp::SystemInfo::Setenv("CLIO_SERVER_CONF", WriteConfig(a.data_mb).c_str(), 1);
  if (!clio::run::CLIO_INIT(clio::run::RuntimeMode::kClient, true) ||
      !clio::cte::core::CLIO_CTE_CLIENT_INIT()) {
    std::fprintf(stderr, "runtime init failed\n");
    return 1;
  }
  cv::Vector<float> vec("linreg_cpu_data", page_bytes, total, nsets, set_size,
                        clio::run::PoolId::GetNull(), 0, 1, capacity);
  vec.EnableStats();
  const u64 epp = vec.ElemsPerPage();
  const u64 np = vec.NumPages();

  // ---- generate into the vector (untimed) ----
  ParallelPages(a.threads, np, [&](unsigned, u64 pg) {
    const u64 lo = pg * epp;
    const u64 cnt = std::min(epp, total - lo);
    vec.Fetch(0, lo, cnt);
    auto h = vec.HoldPage(lo, cnt, /*write=*/true);
    for (u64 i = lo; i < lo + cnt; ++i) h[i] = Elem(i, a.dims);
    vec.Flush(0, lo, cnt);
    vec.UnpinRange(lo, cnt);
  });
  vec.ResetStats();

  // ---- timed: accumulate normal equations ----
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<std::vector<double>> tA(a.threads), tb(a.threads);
  for (unsigned t = 0; t < a.threads; ++t) {
    tA[t].assign(static_cast<size_t>(n) * n, 0.0);
    tb[t].assign(n, 0.0);
  }
  ParallelPages(a.threads, np, [&](unsigned t, u64 pg) {
    const u64 lo = pg * epp;
    const u64 cnt = std::min(epp, total - lo);
    vec.Fetch(0, lo, cnt);
    auto h = vec.HoldPage(lo, cnt);
    const float *p = h.ptr();
    double *A = tA[t].data(), *b = tb[t].data();
    std::vector<double> z(n);
    for (u64 r = 0; r < cnt / row_elems; ++r) {
      const float *row = p + r * row_elems;
      z[0] = 1.0;
      for (unsigned j = 0; j < a.dims; ++j) z[j + 1] = row[j];
      const double y = row[a.dims];
      for (unsigned i = 0; i < n; ++i) {
        b[i] += z[i] * y;
        for (unsigned j = 0; j < n; ++j) A[i * n + j] += z[i] * z[j];
      }
    }
    vec.UnpinRange(lo, cnt);
  });
  std::vector<double> M(static_cast<size_t>(n) * n, 0.0), v(n, 0.0);
  for (unsigned t = 0; t < a.threads; ++t) {
    for (size_t i = 0; i < M.size(); ++i) M[i] += tA[t][i];
    for (unsigned i = 0; i < n; ++i) v[i] += tb[t][i];
  }
  // solve: Gaussian elimination with partial pivoting
  for (unsigned c = 0; c < n; ++c) {
    unsigned piv = c;
    for (unsigned i = c + 1; i < n; ++i)
      if (std::fabs(M[i * n + c]) > std::fabs(M[piv * n + c])) piv = i;
    if (piv != c) {
      for (unsigned j = 0; j < n; ++j) std::swap(M[c * n + j], M[piv * n + j]);
      std::swap(v[c], v[piv]);
    }
    for (unsigned i = c + 1; i < n; ++i) {
      const double f = M[i * n + c] / M[c * n + c];
      for (unsigned j = c; j < n; ++j) M[i * n + j] -= f * M[c * n + j];
      v[i] -= f * v[c];
    }
  }
  std::vector<double> w(n);
  for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
    double s = v[i];
    for (unsigned j = i + 1; j < n; ++j) s -= M[i * n + j] * w[j];
    w[i] = s / M[i * n + i];
  }
  // ---- timed: MSE pass ----
  std::vector<double> tse(a.threads, 0.0);
  ParallelPages(a.threads, np, [&](unsigned t, u64 pg) {
    const u64 lo = pg * epp;
    const u64 cnt = std::min(epp, total - lo);
    vec.Fetch(0, lo, cnt);
    auto h = vec.HoldPage(lo, cnt);
    const float *p = h.ptr();
    for (u64 r = 0; r < cnt / row_elems; ++r) {
      const float *row = p + r * row_elems;
      double pred = w[0];
      for (unsigned j = 0; j < a.dims; ++j) pred += w[j + 1] * row[j];
      const double e = pred - row[a.dims];
      tse[t] += e * e;
    }
    vec.UnpinRange(lo, cnt);
  });
  double se = 0.0;
  for (double x : tse) se += x;
  const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
  const auto s = vec.ReadStats();
  std::printf("RESULT w=");
  for (unsigned i = 0; i < n; ++i) std::printf(i ? ",%.5f" : "%.5f", w[i]);
  std::printf(" mse=%.8f ms=%.3f faults=%llu evicts=%llu\n", se / rows, ms,
              (unsigned long long)s.faults, (unsigned long long)s.evicts);
  std::fflush(stdout);
  return 0;
}

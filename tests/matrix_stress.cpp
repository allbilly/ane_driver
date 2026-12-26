// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Exercise independent DRM opens and changing weights on a real T8103.
#include <freeane.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

static std::atomic<bool> failed{false};
static std::atomic<unsigned long> completed{0};

static void worker(int id, int count, std::chrono::steady_clock::time_point end)
{
    constexpr int n = 576;
    std::vector<uint16_t> w(n * n);
    std::vector<float> x(n), y(n);
    auto *d = freeane_open();
    if (!d) {
        failed = true;
        return;
    }
    for (int i = 0; !failed && (i < count || std::chrono::steady_clock::now() < end); ++i) {
        // Allocate a fresh weight plan each time; distinguish stale data,
        // clients and output offsets with exact binary16 values.
        const int k = (i * 7 + id) % n;
        const int row = (i * 13 + id * 113) % n;
        w[row * n + k] = i % 2 ? 0xb800 : 0x3800;
        x[k] = id + 1;
        const auto before = freeane_submissions(d);
        if (!freeane_matmul(d, 1, n, n, x.data(), w.data(), y.data()) ||
            freeane_submissions(d) <= before) {
            failed = true;
            break;
        }
        for (int j = 0; j < n; ++j) {
            float expected = j == row ? (i % 2 ? -0.5f : 0.5f) * (id + 1) : 0;
            if (y[j] != expected) {
                std::fprintf(stderr, "client %d job %d output %d: %g != %g\n",
                             id, i, j, y[j], expected);
                failed = true;
                break;
            }
        }
        x[k] = 0;
        w[row * n + k] = 0;
        ++completed;
    }
    freeane_close(d);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    int count = std::atoi(argv[1]), seconds = std::atoi(argv[2]);
    if (count < 1 || seconds < 0) return 2;
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::thread a(worker, 0, count, end), b(worker, 1, count, end);
    a.join();
    b.join();
    std::printf("two clients: %lu completed matmuls, %s\n", completed.load(),
                failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}

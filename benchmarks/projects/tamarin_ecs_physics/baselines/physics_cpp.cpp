#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    constexpr int N = 32768;
    constexpr int CHUNKS = 32;
    constexpr int CHUNK = 1024;
    constexpr int STEPS = 2000;

    std::vector<float> x(N), y(N), vx(N), vy(N);
    for (int i = 0; i < N; ++i) {
        uint32_t s = static_cast<uint32_t>(i * 1664525 + 1013904223);
        x[i] = static_cast<float>(s & 1023u) * (1.0f / 1024.0f);
        s = s * 1664525u + 1013904223u;
        y[i] = static_cast<float>(s & 1023u) * (1.0f / 1024.0f);
        vx[i] = 0.0f;
        vy[i] = 0.0f;
    }

    constexpr float cx = 0.5f, cy = 0.5f, eps = 0.01f;
    constexpr float pull = 0.0005f, damp = 0.999f, dt = 0.016f;

    unsigned numThreads = std::thread::hardware_concurrency();
    if (numThreads == 0) numThreads = 4;

    std::atomic<bool> stop{false};
    std::barrier syncPt(static_cast<std::ptrdiff_t>(numThreads + 1));
    std::vector<std::thread> workers;
    workers.reserve(numThreads);
    for (unsigned tid = 0; tid < numThreads; ++tid) {
        workers.emplace_back([&, tid]() {
            for (;;) {
                syncPt.arrive_and_wait();
                if (stop.load(std::memory_order_acquire)) break;
                for (int c = static_cast<int>(tid); c < CHUNKS; c += static_cast<int>(numThreads)) {
                    int base = c * CHUNK;
                    for (int k = 0; k < CHUNK; k += 8) {
                        float px[8], py[8], lvx[8], lvy[8];
                        for (int j = 0; j < 8; ++j) {
                            px[j] = x[base + k + j];
                            py[j] = y[base + k + j];
                            lvx[j] = vx[base + k + j];
                            lvy[j] = vy[base + k + j];
                        }
                        for (int s = 0; s < STEPS; ++s) {
                            for (int j = 0; j < 8; ++j) {
                                float dx = cx - px[j], dy = cy - py[j];
                                float r2 = dx * dx + dy * dy + eps;
                                float inv = 1.0f / r2;
                                lvx[j] = lvx[j] * damp + dx * inv * pull;
                                lvy[j] = lvy[j] * damp + dy * inv * pull;
                                px[j] += lvx[j] * dt;
                                py[j] += lvy[j] * dt;
                            }
                        }
                        for (int j = 0; j < 8; ++j) {
                            x[base + k + j] = px[j];
                            y[base + k + j] = py[j];
                            vx[base + k + j] = lvx[j];
                            vy[base + k + j] = lvy[j];
                        }
                    }
                }
                syncPt.arrive_and_wait();
            }
        });
    }

    auto t0 = std::chrono::steady_clock::now();
    syncPt.arrive_and_wait();
    syncPt.arrive_and_wait();
    auto t1 = std::chrono::steady_clock::now();

    stop.store(true, std::memory_order_release);
    syncPt.arrive_and_wait();
    for (auto& w : workers) w.join();

    double sumX = 0.0, sumY = 0.0;
    for (int i = 0; i < N; ++i) {
        sumX += static_cast<double>(x[i]);
        sumY += static_cast<double>(y[i]);
    }
    double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double mps = (static_cast<double>(N) * STEPS / 1e6) / (elapsedMs / 1000.0);
    std::printf("cpp20_ecs: bodies=%d steps=%d sum_x=%.6f sum_y=%.6f elapsed_ms=%.4f mbody_steps_per_sec=%.3f\n",
                N, STEPS, sumX, sumY, elapsedMs, mps);
    return 0;
}

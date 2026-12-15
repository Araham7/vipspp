// Threads: 8 threads x 200 iterations, each with its own Image, plus shared const use of one Image.
// Run it under ThreadSanitizer in CI (see .github/workflows/ci.yml).
#include <vipspp/vipspp.hpp>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

static std::string fixture(const std::string &name) {
    std::ifstream in(std::string(VIPSPP_FIXTURES) + "/" + name, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

int main() {
    using namespace vipspp;
    const std::string land = fixture("landscape.jpg"), alpha = fixture("alpha.png");
    std::atomic<int> failures{0}, done{0};
    const Image shared = Image::load(land).resize(64, 48);
    const Image logo = Image::load(alpha);
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 200; i++) {
                try {
                    Image img = Image::load(land);
                    img.resize(48 + t, 32 + i % 16);
                    if (i % 3 == 0) img.watermark(logo, {.sizePercent = 30});
                    if (i % 3 == 1) img.brightness(10).sepia();
                    if (i % 3 == 2) img.round(RoundMax).border(2, {255, 0, 0, 255});
                    if (i % 2) img.webp();
                    std::string out = img.toBuffer();
                    Image copy = shared;  // copies of a shared image, changed per thread
                    copy.blur(1 + t * 0.1);
                    std::string a = copy.toBuffer(), b = shared.toBuffer();
                    if (out.empty() || a.empty() || b.empty()) failures++;
                    done++;
                } catch (const std::exception &e) {
                    std::fprintf(stderr, "thread %d: %s\n", t, e.what());
                    failures++;
                }
            }
        });
    }
    for (auto &th : threads) th.join();
    std::printf("%d iterations, %d failures\n", done.load(), failures.load());

    // Regression (0.4.1): a fuzzer-found corrupt GIF used to abort the process with libvips'
    // "threadpool.c: assertion failed: (!pool->stop)" when libvips ran several worker threads per image.
    // With the default (1 worker per operation) it must only ever throw vipspp::Error, from many
    // application threads at once. Run 8 threads x 150 loads.
    const std::string corrupt = fixture("fuzz-threadpool-race.gif");
    std::atomic<int> rounds{0}, unexpected{0};
    std::vector<std::thread> crashers;
    for (int t = 0; t < 8; t++)
        crashers.emplace_back([&, t] {
            for (int i = 0; i < 150; i++) {
                try {
                    Image img = Image::load(corrupt, {.maxPixels = 2048 * 2048, .allPages = (i + t) % 2 == 0, .timeoutMs = 2000});
                    img.resize(32, 32).png({.compression = 1});
                    (void)img.toBuffer();
                } catch (const Error &) {
                } catch (...) {
                    unexpected++;
                }
                rounds++;
            }
        });
    for (auto &th : crashers) th.join();
    std::printf("corrupt GIF: %d loads, %d unexpected exceptions\n", rounds.load(), unexpected.load());
    return failures == 0 && done == 1600 && rounds == 1200 && unexpected == 0 ? 0 : 1;
}

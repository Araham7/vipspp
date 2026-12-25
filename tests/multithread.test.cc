// Several libvips worker threads per image (Config::concurrency = 8), for a libvips that has the
// threadpool race fix (libvips/libvips#5430; scripts/build-fixed-libvips.sh). Built only with
// -DVIPSPP_TEST_MULTITHREAD=ON (on by default when vipspp sees the fixed libvips).
//
// The fuzzer's corrupt GIF (tests/fixtures/fuzz-threadpool-race.gif) is loaded many times from 8
// application threads at once. On an unfixed libvips built with asserts (debug / -O0) this aborts the
// process now and then with "vips_worker_allocate: assertion failed: (!pool->stop)"; with the fix it
// must only ever throw vipspp::Error. Normal images are checked too: same result as with 1 thread.
//
//   VIPSPP_MT_ROUNDS=N   loads of the corrupt GIF per thread (default 300)
#include <vipspp/vipspp.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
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

static std::string render(const std::string &bytes) {
    vipspp::Image img = vipspp::Image::load(bytes);
    img.resize(160, 120).blur(1.5).sharpen().png({.compression = 1});
    return img.toBuffer();
}

int main() {
    using namespace vipspp;
    std::printf("libvips %s, threadpool fix seen at build time: %s\n", libvipsVersion().c_str(),
                libvipsThreadpoolFixed() ? "yes" : "no");
    const std::string land = fixture("landscape.jpg"), corrupt = fixture("fuzz-threadpool-race.gif");

    const std::string one = render(land);  // reference with the default: 1 worker
    if (concurrency() != 1) {
        std::fprintf(stderr, "default concurrency is %d, expected 1\n", concurrency());
        return 1;
    }
    configure({.concurrency = 8});
    if (concurrency() != 8) {
        std::fprintf(stderr, "configure({.concurrency = 8}) left %d\n", concurrency());
        return 1;
    }
    try {
        configure({.concurrency = -2});
        std::fprintf(stderr, "concurrency -2 was accepted\n");
        return 1;
    } catch (const Error &) {
    }
    configure({.concurrency = 8});

    int rounds = 300;
    if (const char *r = std::getenv("VIPSPP_MT_ROUNDS")) rounds = std::max(1, std::atoi(r));

    std::atomic<int> loads{0}, unexpected{0}, mismatch{0}, normal{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++)
        threads.emplace_back([&, t] {
            for (int i = 0; i < rounds; i++) {
                try {
                    Image img = Image::load(corrupt, {.maxPixels = 2048 * 2048, .allPages = (i + t) % 2 == 0, .timeoutMs = 2000});
                    img.resize(32, 32).png({.compression = 1});
                    (void)img.toBuffer();
                } catch (const Error &) {
                } catch (...) {
                    unexpected++;
                }
                loads++;
                if (i % 10 == 0) {
                    try {
                        if (render(land) != one) mismatch++;
                        normal++;
                    } catch (const std::exception &e) {
                        std::fprintf(stderr, "thread %d: %s\n", t, e.what());
                        mismatch++;
                    }
                }
            }
        });
    for (auto &th : threads) th.join();
    std::printf("8 libvips threads per image: %d corrupt GIF loads, %d unexpected exceptions; %d normal renders, %d differ from 1 thread\n",
                loads.load(), unexpected.load(), normal.load(), mismatch.load());
    configure({.concurrency = -1});
    std::printf("concurrency -1 -> %d (CPU cores %u)\n", concurrency(), std::thread::hardware_concurrency());
    return unexpected == 0 && mismatch == 0 && loads == 8 * rounds && concurrency() >= 1 ? 0 : 1;
}

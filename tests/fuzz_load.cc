// libFuzzer target: any bytes through load -> resize -> encode must either work or throw
// vipspp::Error, never crash. Build with -DVIPSPP_BUILD_FUZZERS=ON and clang, then:
//   ./build/vipspp_fuzz_load -max_total_time=60 corpus/ tests/fixtures/
#include <vipspp/vipspp.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
    std::string_view bytes(reinterpret_cast<const char *>(data), size);
    try {
        auto info = vipspp::metadata(bytes);
        (void)info;
        auto img = vipspp::Image::load(bytes, {.maxPixels = 2048 * 2048, .allPages = size % 2 == 0, .timeoutMs = 2000});
        img.resize(32, 32).png({.compression = 1});
        auto out = img.toBuffer();
        (void)out;
    } catch (const vipspp::Error &) {
        // expected for bad input
    }
    return 0;
}

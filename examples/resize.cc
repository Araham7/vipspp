/* vipspp-resize: resize and convert one image.

     vipspp-resize photo.jpg avatar.webp 200 200            # cover (crop to fill), WebP from the extension
     vipspp-resize photo.jpg small.jpg 800 0 inside         # width 800, height from the aspect ratio
     vipspp-resize photo.heic photo.avif 1200 1200 inside   # HEIC -> AVIF                            */
#include <vipspp/vipspp.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

int main(int argc, char **argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: %s IN OUT WIDTH HEIGHT [cover|inside|fill|attention]\n", argv[0]);
        return 2;
    }
    try {
        std::ifstream in(argv[1], std::ios::binary);
        if (!in) throw vipspp::Error(std::string("cannot open ") + argv[1]);
        std::ostringstream ss;
        ss << in.rdbuf();

        std::string mode = argc > 5 ? argv[5] : "cover";
        vipspp::ResizeOptions opts;
        if (mode == "inside") opts.fit = vipspp::Fit::Inside;
        else if (mode == "fill") opts.fit = vipspp::Fit::Fill;
        else if (mode == "attention") opts.position = vipspp::Position::Attention;

        std::string outPath = argv[2];
        std::string ext = outPath.substr(outPath.find_last_of('.') + 1);
        auto format = vipspp::formatFromString(ext);
        if (!format) throw vipspp::Error("unknown output extension ." + ext + " (use jpg, png, webp or avif)");

        auto img = vipspp::Image::load(ss.str());
        img.resize(std::atoi(argv[3]), std::atoi(argv[4]), opts).toFormat(*format);
        std::string bytes = img.toBuffer();
        std::ofstream(outPath, std::ios::binary) << bytes;
        std::printf("%s: %dx%d %s, %zu bytes\n", outPath.c_str(), img.width(), img.height(),
                    vipspp::toString(*format).c_str(), bytes.size());
    } catch (const std::exception &e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

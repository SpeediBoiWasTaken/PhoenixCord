#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "pe_patch.h"

[[noreturn]] void fail(const char* msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    std::exit(1);
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), {});
    auto out = patchImage(b);
    std::ofstream(argv[2], std::ios::binary).write((const char*)out.data(), out.size());
    std::printf("ok %zu -> %zu bytes\n", b.size(), out.size());
}

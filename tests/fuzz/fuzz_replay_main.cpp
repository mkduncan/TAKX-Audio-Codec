// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
// Standalone corpus replay driver for libFuzzer targets (runs on any compiler without -fsanitize=fuzzer).
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

namespace {

    bool replay_file(const std::filesystem::path &p) {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        std::streamoff const sz = ifs.tellg();
        if (sz < 0) return false;
        std::vector<uint8_t> buf(static_cast<size_t>(sz));
        ifs.seekg(0, std::ios::beg);
        if (sz > 0 && !ifs.read(reinterpret_cast<char *>(buf.data()), sz)) return false;
        (void)LLVMFuzzerTestOneInput(buf.data(), buf.size());
        return true;
    }

} // namespace

int main(int argc, char **argv) {
    namespace fs = std::filesystem;
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <file-or-dir> [...]\n";
        return 1;
    }
    size_t count = 0;
    for (int i = 1; i < argc; ++i) {
        fs::path const p(argv[i]);
        if (fs::is_directory(p)) {
            for (const auto &entry : fs::recursive_directory_iterator(p)) {
                if (entry.is_regular_file()) {
                    if (replay_file(entry.path())) ++count;
                }
            }
        } else if (fs::is_regular_file(p)) {
            if (replay_file(p)) ++count;
        }
    }
    std::cout << "SUMMARY [fuzz_corpus_replay]: replayed=" << count << "\n";
    return 0;
}

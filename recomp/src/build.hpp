// b3recomp build: compiles generated code into the game library (see build.cpp).
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace b3 {

struct BuildOptions {
    std::filesystem::path gen_dir, out_lib, runtime_lib, toolchain, include_dir, obj_dir, self_dir;
    std::vector<std::string> defines;
    int opt = 2;
    unsigned jobs = 0;  // 0: from cores and free memory
};

int cmd_build(const BuildOptions& o);

}  // namespace b3

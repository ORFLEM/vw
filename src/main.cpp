#include "init.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#ifndef VW_VERSION
#define VW_VERSION "unknown"
#endif

namespace {

constexpr std::string_view usage =
    "usage: vw --init [DIR] | --init-nix [DIR] | --version | --help\n"
    "\n"
    "      --init [DIR]     start a C++ project in DIR (default: .): writes\n"
    "                       CMakeLists.txt, main.cpp and .gitignore, then builds it\n"
    "      --init-nix [DIR] the same with a flake.nix, locked and built in its dev shell\n"
    "  -V, --version        print the version and exit\n"
    "  -h, --help           print this help and exit\n";

int run(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << usage;
    return EXIT_FAILURE;
  }
  const std::string_view argument(argv[1]);
  if (argument == "--init" || argument == "--init-nix") {
    std::filesystem::path directory = ".";
    int index = 1;
    if (index + 1 < argc && argv[index + 1][0] != '-') directory = argv[++index];
    if (index + 1 < argc) throw std::runtime_error(std::string(argument) + " takes only a directory");
    return vw::cli::init_project(directory, argument == "--init" ? vw::cli::InitKind::cmake
                                                                 : vw::cli::InitKind::nix);
  }
  if (argc > 2) throw std::runtime_error(std::string(argument) + " takes no arguments");
  if (argument == "-V" || argument == "--version") {
    std::cout << "vw " << VW_VERSION << '\n';
    return EXIT_SUCCESS;
  }
  if (argument == "-h" || argument == "--help") {
    std::cout << usage;
    return EXIT_SUCCESS;
  }
  throw std::runtime_error("unknown argument: " + std::string(argument) + " (see --help)");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "vw: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}

cmake_minimum_required(VERSION 3.20)
project(seir_slang_phase0 LANGUAGES CXX)

# Isolated feasibility probe only; never included by SigFlow's production build.
if(NOT DEFINED SLANG_LOCAL_PREFIX)
  message(FATAL_ERROR "Set SLANG_LOCAL_PREFIX to an existing local slang-gcc install")
endif()
find_package(slang CONFIG REQUIRED PATHS "${SLANG_LOCAL_PREFIX}" NO_DEFAULT_PATH)
add_executable(seir_slang_probe main.cpp)
target_link_libraries(seir_slang_probe PRIVATE slang::slang)
target_compile_features(seir_slang_probe PRIVATE cxx_std_20)

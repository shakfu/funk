# Hosts built against an installed funk, through find_package (embed/package);
# the example docs/embedding.md walks through
cmake_minimum_required(VERSION 3.20)
project(package C)
set(CMAKE_C_STANDARD 11)
find_package(funk ${FUNK_VERSION} EXACT REQUIRED)
add_executable(host host.c)
target_link_libraries(host PRIVATE funk::libfunk)
target_compile_definitions(host PRIVATE FUNK_MODULE_DIR="${FUNK_MODULE_DIR}")
find_package(funkgraph ${FUNK_VERSION} EXACT REQUIRED)
add_executable(graphhost graphhost.c)
target_link_libraries(graphhost PRIVATE funkgraph::funkgraph)
target_compile_definitions(graphhost PRIVATE FUNKGRAPH_DSP_LIB="${FUNKGRAPH_DSP_LIB}")

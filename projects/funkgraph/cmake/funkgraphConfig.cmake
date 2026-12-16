# find_package(funkgraph): the target funkgraph::funkgraph (CMakeLists.txt),
# FUNKGRAPH_INCLUDE_DIR for graph.fk's foreign imports (-I), and
# FUNKGRAPH_DSP_LIB, lib/kernels.fk's kernels for dlopen
include(CMakeFindDependencyMacro)
find_dependency(Threads)
include(${CMAKE_CURRENT_LIST_DIR}/funkgraphTargets.cmake)
get_filename_component(_funkgraph_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(FUNKGRAPH_INCLUDE_DIR "${_funkgraph_prefix}/include/funkgraph")
set(FUNKGRAPH_DSP_LIB "${_funkgraph_prefix}/lib/funk/funkdsp.so")
unset(_funkgraph_prefix)

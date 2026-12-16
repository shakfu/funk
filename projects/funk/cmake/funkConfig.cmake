# find_package(funk): the target funk::libfunk (CMakeLists.txt), and
# FUNK_MODULE_DIR, lib/'s modules (pattern, control, ...) for funk_module_dir
include(CMakeFindDependencyMacro)
find_dependency(Threads)
include(${CMAKE_CURRENT_LIST_DIR}/funkTargets.cmake)
get_filename_component(_funk_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(FUNK_MODULE_DIR "${_funk_prefix}/share/funk/lib")
unset(_funk_prefix)

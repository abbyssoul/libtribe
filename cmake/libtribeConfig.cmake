include(CMakeFindDependencyMacro)
find_dependency(libsolace CONFIG)
find_dependency(libtextparse CONFIG)
include("${CMAKE_CURRENT_LIST_DIR}/libtribeTargets.cmake")

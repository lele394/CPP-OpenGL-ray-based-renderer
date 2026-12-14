cmake_minimum_required(VERSION 3.10)
project(ShaderDemo)

set(CMAKE_CXX_STANDARD 17)

# Use system OpenGL
find_package(OpenGL REQUIRED)

# Vendored GLFW (static) -- replaces the missing system glfw3 pkg-config module
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(deps/glfw EXCLUDE_FROM_ALL)

# Vendored GLM (header-only)
add_library(glm INTERFACE)
target_include_directories(glm INTERFACE deps/glm)

# Add GLAD (from source)
add_library(glad STATIC deps/glad/src/gl.c)
target_include_directories(glad PUBLIC deps/glad/include)

# Add executable
add_executable(ShaderDemo main.cpp)

# Include paths
target_include_directories(ShaderDemo PRIVATE
    deps/glad/include
)

# Link everything
target_link_libraries(ShaderDemo PRIVATE
    glad
    glfw
    glm
    OpenGL::GL
)

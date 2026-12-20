cmake_minimum_required(VERSION 3.20)
project(CircleRoom C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Hardening for everything that parses files: stack canaries, checked string/memory calls.
if(MINGW)
  add_compile_options(-fstack-protector-strong "$<$<CONFIG:Release>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=2>")
endif()

# --- GLFW (vendored in third_party/glfw) ---
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/glfw EXCLUDE_FROM_ALL)

# --- Dear ImGui (vendored in third_party/imgui) ---
set(IMGUI_DIR ${CMAKE_SOURCE_DIR}/third_party/imgui)
add_library(imgui STATIC
  ${IMGUI_DIR}/imgui.cpp
  ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp
  ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
  ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(imgui PUBLIC glfw)

# --- LibRaw 0.22.3 (RAW camera files; used under CDDL-1.0, see third_party/libraw/LICENSE.CDDL) ---
file(GLOB_RECURSE LIBRAW_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/third_party/libraw/src/*.cpp)
add_library(libraw STATIC ${LIBRAW_SOURCES})
target_include_directories(libraw PUBLIC ${CMAKE_SOURCE_DIR}/third_party/libraw)
target_compile_definitions(libraw PUBLIC LIBRAW_NODLL)
target_compile_options(libraw PRIVATE -w -O2)
target_link_libraries(libraw PUBLIC ws2_32)

# --- App ---
file(GLOB APP_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp ${CMAKE_SOURCE_DIR}/src/ai/*.cpp)
set(APP_RC "")
if(WIN32)
  set(APP_RC ${CMAKE_SOURCE_DIR}/res/circleroom.rc)  # icon + version info
  # windres does not report the #include, so a version bump must rebuild the resource explicitly
  set_source_files_properties(${APP_RC} PROPERTIES OBJECT_DEPENDS ${CMAKE_SOURCE_DIR}/src/version.h)
endif()
add_executable(CircleRoom WIN32 ${APP_SOURCES} ${APP_RC})
target_include_directories(CircleRoom PRIVATE src third_party/stb third_party/onnxruntime/include)
target_link_libraries(CircleRoom PRIVATE imgui glfw libraw comdlg32 shell32 ole32 oleaut32 uuid windowscodecs psapi advapi32 gdi32 user32)
if(MINGW)
  # WINHTTP, bcrypt and CRYPT32 are not "known DLLs": Windows would look for them next to the exe
  # first, before main() can forbid it. Loaded on first use instead, they come from System32.
  foreach(lib winhttp bcrypt crypt32)
    set(def ${CMAKE_SOURCE_DIR}/res/${lib}.def)
    set(out ${CMAKE_BINARY_DIR}/lib${lib}_delay.a)
    add_custom_command(OUTPUT ${out} COMMAND ${CMAKE_DLLTOOL} -d ${def} --output-delaylib ${out} DEPENDS ${def})
    target_sources(CircleRoom PRIVATE ${out})
    target_link_libraries(CircleRoom PRIVATE ${out})
  endforeach()
  target_compile_options(CircleRoom PRIVATE -Wall -Wno-unused-function)
  target_link_options(CircleRoom PRIVATE -static -static-libgcc -static-libstdc++ $<$<CONFIG:Release>:-s>
    -Wl,--dynamicbase,--high-entropy-va,--nxcompat,--tsaware)
endif()

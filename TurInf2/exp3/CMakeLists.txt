set(TARGET llama3-npu-trace-demo)
add_executable(${TARGET} main.cpp)
install(TARGETS ${TARGET} RUNTIME)
target_link_libraries(${TARGET} PRIVATE llama ggml-hexagon ${CMAKE_THREAD_LIBS_INIT})
target_compile_features(${TARGET} PRIVATE cxx_std_17)
target_include_directories(${TARGET} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/trace)

if (GGML_HEXAGON)
    include(ExternalProject)

    set(EXP3_HEXAGON_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../ggml/src/ggml-hexagon)
    set(EXP3_HOST_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/ggml-hexagon.cpp)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    execute_process(
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/patch-host.py
            ${EXP3_HEXAGON_SOURCE_DIR}/ggml-hexagon.cpp ${EXP3_HOST_SOURCE}
        RESULT_VARIABLE EXP3_PATCH_RESULT
        COMMAND_ERROR_IS_FATAL ANY)

    get_target_property(EXP3_GGML_SOURCES ggml-hexagon SOURCES)
    set(EXP3_GGML_SOURCES_NEW)
    foreach(SOURCE ${EXP3_GGML_SOURCES})
        if (SOURCE MATCHES "(^|/)ggml-hexagon\\.cpp$")
            continue()
        endif()
        if (IS_ABSOLUTE "${SOURCE}" OR SOURCE MATCHES "^\\$<")
            list(APPEND EXP3_GGML_SOURCES_NEW "${SOURCE}")
        else()
            get_filename_component(SOURCE_ABS "${SOURCE}" ABSOLUTE BASE_DIR "${EXP3_HEXAGON_SOURCE_DIR}")
            list(APPEND EXP3_GGML_SOURCES_NEW "${SOURCE_ABS}")
        endif()
    endforeach()
    list(APPEND EXP3_GGML_SOURCES_NEW ${EXP3_HOST_SOURCE} ${CMAKE_CURRENT_SOURCE_DIR}/trace/exp3-host-trace.cpp)
    set_property(TARGET ggml-hexagon PROPERTY SOURCES "${EXP3_GGML_SOURCES_NEW}")
    target_include_directories(ggml-hexagon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/trace)
    # patched ggml-hexagon.cpp lives outside its source dir, restore the
    # source-root include that the native same-dir quote includes relied on
    target_include_directories(ggml-hexagon PRIVATE ${EXP3_HEXAGON_SOURCE_DIR})
    # exp3 htp_iface.h (superset with trace rpc) must shadow the native one
    target_include_directories(ggml-hexagon BEFORE PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

    add_library(htp_iface_exp3 OBJECT ${CMAKE_CURRENT_BINARY_DIR}/htp_iface_stub.c)
    set_target_properties(htp_iface_exp3 PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(htp_iface_exp3 PUBLIC
        ${HEXAGON_SDK_ROOT}/incs
        ${HEXAGON_SDK_ROOT}/incs/stddef
        ${HEXAGON_SDK_ROOT}/utils/examples
        ${CMAKE_CURRENT_SOURCE_DIR}/htp
        ${CMAKE_CURRENT_BINARY_DIR})
    # qaic path (proj-qaic_src) is set by hexagon_fun.cmake, same as native ggml-hexagon
    include(${HEXAGON_SDK_ROOT}/build/cmake/hexagon_fun.cmake)
    build_idl(${CMAKE_CURRENT_SOURCE_DIR}/htp/htp_iface.idl htp_iface_exp3)
    if (CMAKE_SYSTEM_NAME MATCHES Android)
        target_link_options(htp_iface_exp3 PUBLIC -llog -ldl)
    elseif (CMAKE_SYSTEM_NAME MATCHES Windows)
        target_precompile_headers(htp_iface_exp3 PUBLIC <sal.h>)
    else()
        target_link_options(htp_iface_exp3 PUBLIC -ldl)
    endif()
    get_target_property(EXP3_GGML_LINK_LIBRARIES ggml-hexagon LINK_LIBRARIES)
    list(REMOVE_ITEM EXP3_GGML_LINK_LIBRARIES htp_iface)
    set_property(TARGET ggml-hexagon PROPERTY LINK_LIBRARIES "${EXP3_GGML_LINK_LIBRARIES}")
    target_link_libraries(ggml-hexagon PRIVATE htp_iface_exp3)

    set(EXP3_HTP_SOURCE_DIR ${CMAKE_CURRENT_BINARY_DIR}/htp-source)
    set(EXP3_HTP_SKEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/skels)
    file(REMOVE_RECURSE ${EXP3_HTP_SOURCE_DIR})
    file(MAKE_DIRECTORY ${EXP3_HTP_SKEL_DIR})
    file(COPY ${EXP3_HEXAGON_SOURCE_DIR}/htp/ DESTINATION ${EXP3_HTP_SOURCE_DIR})
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/htp/ DESTINATION ${EXP3_HTP_SOURCE_DIR})
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/trace/exp3-trace.c DESTINATION ${EXP3_HTP_SOURCE_DIR})
    file(READ ${EXP3_HTP_SOURCE_DIR}/CMakeLists.txt EXP3_HTP_CMAKE)
    string(REPLACE "    hmx-queue.c\n" "    hmx-queue.c\n    exp3-trace.c\n" EXP3_HTP_CMAKE "${EXP3_HTP_CMAKE}")
    if (NOT EXP3_HTP_CMAKE MATCHES "exp3-trace\\.c")
        message(FATAL_ERROR "Failed to add exp3-trace.c to the HTP build")
    endif()
    file(WRITE ${EXP3_HTP_SOURCE_DIR}/CMakeLists.txt "${EXP3_HTP_CMAKE}")

    foreach(V ${GGML_HEXAGON_HTP_ARCHS})
        ExternalProject_Add(htp-exp3-${V}
            SOURCE_DIR ${EXP3_HTP_SOURCE_DIR}
            DOWNLOAD_COMMAND ""
            UPDATE_COMMAND ""
            PATCH_COMMAND ""
            BUILD_ALWAYS ON
            CMAKE_ARGS
                -DCMAKE_BUILD_TYPE=${GGML_HEXAGON_HTP_BUILD_TYPE}
                -DCMAKE_TOOLCHAIN_FILE=${EXP3_HTP_SOURCE_DIR}/cmake-toolchain.cmake
                -DCMAKE_INSTALL_LIBDIR=${EXP3_HTP_SKEL_DIR}
                -DCMAKE_PROJECT_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/htp/inject.cmake
                -DEXP3_REPO_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/../..
                -DEXP3_TRACE_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/trace
                -DHEXAGON_SDK_ROOT=${HEXAGON_SDK_ROOT}
                -DHEXAGON_TOOLS_ROOT=${HEXAGON_TOOLS_ROOT}
                -DHEXAGON_HTP_DEBUG=${GGML_HEXAGON_HTP_DEBUG}
                -DDSP_VERSION=${V}
                -DPython3_EXECUTABLE=${Python3_EXECUTABLE}
                -DPREBUILT_LIB_DIR=toolv21_${V})
        ExternalProject_Add_Step(htp-exp3-${V} sync-exp3
            COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/htp ${EXP3_HTP_SOURCE_DIR}
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/trace/exp3-trace.c ${EXP3_HTP_SOURCE_DIR}/exp3-trace.c
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/trace/exp3-trace.h ${EXP3_HTP_SOURCE_DIR}/exp3-trace.h
            ALWAYS 1
            DEPENDERS build)
        install(FILES ${EXP3_HTP_SKEL_DIR}/libggml-htp-${V}.so TYPE LIB)
    endforeach()
endif()

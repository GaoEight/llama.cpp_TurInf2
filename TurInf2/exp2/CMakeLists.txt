set(TARGET llama3-hmx-idle-demo)
add_executable(${TARGET} main.cpp)
install(TARGETS ${TARGET} RUNTIME)
target_link_libraries(${TARGET} PRIVATE llama ${CMAKE_THREAD_LIBS_INIT})
target_compile_features(${TARGET} PRIVATE cxx_std_17)

if (GGML_HEXAGON)
    include(ExternalProject)

    set(EXP2_HTP_SOURCE_DIR ${CMAKE_CURRENT_BINARY_DIR}/htp-source)
    set(EXP2_HTP_SKEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/skels)
    file(REMOVE_RECURSE ${EXP2_HTP_SOURCE_DIR})
    file(MAKE_DIRECTORY ${EXP2_HTP_SKEL_DIR})
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/../../ggml/src/ggml-hexagon/htp/ DESTINATION ${EXP2_HTP_SOURCE_DIR})
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/htp/hmx-queue.c DESTINATION ${EXP2_HTP_SOURCE_DIR})

    foreach(V ${GGML_HEXAGON_HTP_ARCHS})
        ExternalProject_Add(htp-exp2-${V}
            SOURCE_DIR ${EXP2_HTP_SOURCE_DIR}
            DOWNLOAD_COMMAND ""
            UPDATE_COMMAND ""
            PATCH_COMMAND ""
            BUILD_ALWAYS ON
            CMAKE_ARGS
                -DCMAKE_BUILD_TYPE=${GGML_HEXAGON_HTP_BUILD_TYPE}
                -DCMAKE_TOOLCHAIN_FILE=${EXP2_HTP_SOURCE_DIR}/cmake-toolchain.cmake
                -DCMAKE_INSTALL_LIBDIR=${EXP2_HTP_SKEL_DIR}
                -DCMAKE_PROJECT_INCLUDE=${CMAKE_CURRENT_SOURCE_DIR}/htp/inject.cmake
                -DEXP2_HMX_POWER_HOOK=${CMAKE_CURRENT_SOURCE_DIR}/htp/hmx-power-hook.h
                -DEXP2_REPO_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/../..
                -DHEXAGON_SDK_ROOT=${HEXAGON_SDK_ROOT}
                -DHEXAGON_TOOLS_ROOT=${HEXAGON_TOOLS_ROOT}
                -DHEXAGON_HTP_DEBUG=${GGML_HEXAGON_HTP_DEBUG}
                -DDSP_VERSION=${V}
                -DPython3_EXECUTABLE=${Python3_EXECUTABLE}
                -DPREBUILT_LIB_DIR=toolv21_${V})
        ExternalProject_Add_Step(htp-exp2-${V} sync-exp2
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/htp/hmx-queue.c ${EXP2_HTP_SOURCE_DIR}/hmx-queue.c
            DEPENDERS build)
        install(FILES ${EXP2_HTP_SKEL_DIR}/libggml-htp-${V}.so TYPE LIB)
    endforeach()
endif()

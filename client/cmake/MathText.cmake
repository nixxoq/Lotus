include(FetchContent)

function(localfirstkb_add_math_text)
    set(QT_VERSION_MAJOR 6)
    set(BUILD_SHARED_LIBS ON)
    set(JKQtPlotter_BUILD_LIB_JKQTMATH OFF)
    set(JKQtPlotter_BUILD_LIB_JKQTFASTPLOTTER OFF)
    set(JKQtPlotter_BUILD_LIB_JKQTPLOTTER OFF)
    set(JKQtPlotter_BUILD_LIB_JKQTMATHTEXT ON)
    set(JKQtPlotter_BUILD_INCLUDE_FIRAMATH_FONTS OFF)
    set(JKQtPlotter_BUILD_FORCE_NO_PRINTER_SUPPORT ON)
    set(JKQtPlotter_BUILD_WITH_PRECOMPILED_HEADERS OFF)
    set(JKQtPlotter_BUILD_WITH_TIMING_INFO_OUTPUT OFF)

    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(JKQtPlotter
        URL https://codeload.github.com/jkriege2/JKQtPlotter/tar.gz/refs/tags/v5.0.0-beta2
        URL_HASH SHA256=0c52c2abf65246596e7cedea39ef0ce9b79d8084453e80d0dfd7b8119081cf1b
    )
    FetchContent_MakeAvailable(JKQtPlotter)
endfunction()

localfirstkb_add_math_text()

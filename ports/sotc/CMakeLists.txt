add_bluepoint_ps3_port(
    TARGET      sotc_port
    OUTPUT_NAME sotc
    RECOMP_DIR  "${SOTC_RECOMP_DIR}"
    SPU_DIR     "${SOTC_SPU_DIR}"
    SOURCES
        sotc_main.cpp
        sotc_stubs.cpp
)

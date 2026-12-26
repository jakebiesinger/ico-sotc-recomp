add_bluepoint_ps3_port(
    TARGET      ico_port
    OUTPUT_NAME ico
    RECOMP_DIR  "${ICO_RECOMP_DIR}"
    SPU_DIR     "${ICO_SPU_DIR}"
    SOURCES
        ico_main.cpp
        ico_stubs.cpp
)

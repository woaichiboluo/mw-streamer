find_path(RGA_INCLUDE_DIR NAMES rga.h PATH_SUFFIXES rga)
find_library(RGA_LIBRARY NAMES rga)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(RGA REQUIRED_VARS RGA_LIBRARY RGA_INCLUDE_DIR)

if(RGA_FOUND AND NOT TARGET RGA::RGA)
    add_library(RGA::RGA UNKNOWN IMPORTED)
    set_target_properties(RGA::RGA PROPERTIES
        IMPORTED_LOCATION "${RGA_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${RGA_INCLUDE_DIR}")
endif()

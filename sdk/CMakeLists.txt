# sp-1ral SDK (Zephyr module CMake)

zephyr_include_directories(include)

add_subdirectory(drivers)
add_subdirectory_ifdef(CONFIG_SPRL lib/sprl)

cmake_minimum_required(VERSION 3.13)

# Pull in the Pico SDK (must be before project())
include(pico_sdk_import.cmake)

project(final_project C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# Final Project — Real-Time Signal Monitor

add_executable(final_project
    main.c
    ssd1306.c
    si5351.c
)

pico_generate_pio_header(final_project ${CMAKE_CURRENT_LIST_DIR}/i2s_rx.pio)
pico_generate_pio_header(final_project ${CMAKE_CURRENT_LIST_DIR}/ws2812.pio)

target_include_directories(final_project PRIVATE ${CMAKE_CURRENT_LIST_DIR})

target_link_libraries(final_project
    pico_stdlib
    hardware_clocks
    hardware_pio
    hardware_dma
    hardware_irq
    hardware_i2c
    pico_multicore
)

pico_enable_stdio_usb(final_project 1)
pico_enable_stdio_uart(final_project 0)

pico_add_extra_outputs(final_project)

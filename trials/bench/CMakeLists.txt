# Trial C of PLAN.md: a measurement firmware to run on the board.

add_executable(trial_bench main.c)
pimix_kernel_image(trial_bench)
target_link_libraries(trial_bench pico_time hardware_i2c hardware_spi)

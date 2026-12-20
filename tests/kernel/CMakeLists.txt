# The firmware that phase 1 of PLAN.md is tested with.

add_executable(kernel_test main.c regs.S)
pimix_kernel_image(kernel_test)

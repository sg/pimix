# The firmware that the kernel core is tested with under load.

add_executable(kernel_test main.c regs.S)
pimix_kernel_image(kernel_test)

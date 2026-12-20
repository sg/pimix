#include <stdlib.h>

extern char **environ;
int main(int argc, char **argv, char **envp);
void __libc_init_array(void);

void __pimix_start(int argc, char **argv, char **envp)
{
    environ = envp;
    __libc_init_array();
    exit(main(argc, argv, envp));
}

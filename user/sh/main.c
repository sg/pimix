#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "input.h"
#include "sh.h"

extern char **environ;
int set_options(const char *arg);

const char *self_path(void)
{
#ifdef __pimix__
    return "/bin/sh";
#else
    // where the tests on the build machine have put the shell
    static char path[1024];

    if (!path[0]) {
        ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);

        if (n <= 0)
            return "/bin/sh";
        path[n] = 0;
    }
    return path;
#endif
}

static void read_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return;
    struct input *in = input_fd(fd, 1, 0);

    sh.function_depth++;
    run_input(in);
    sh.function_depth--;
    if (sh.unwind == U_RETURN)
        sh.unwind = U_NONE;
    input_free(in);
}

// What a shell started in place of a copy of another is told: the pipe to read the other's
// variables, functions and aliases from, its $?, $$ and $!, and whether the aliases are still
// to be put in place in the commands it is given. Returns the last.
static int take_state(const char *info)
{
    int fd = -1, status = 0, pid = 0, last_bg = 0, unparsed = 0;

    if (sscanf(info, "%d,%d,%d,%d,%d", &fd, &status, &pid, &last_bg, &unparsed) != 5)
        fatal("--sub is for the shell's own use");
    if (fd >= 0) {
        struct input *in = input_fd(fd, 1, 0);

        run_input(in);
        input_free(in);
        sh.unwind = U_NONE;
    }
    sh.status = status;
    sh.pid = (pid_t)pid;
    sh.last_bg = (pid_t)last_bg;
    return unparsed;
}

int main(int argc, char **argv)
{
    const char *command = NULL, *state = NULL;
    int unparsed = 1;
    int from_stdin = 0, force_interactive = 0, login = argv[0] && argv[0][0] == '-';
    int i = 1, status;

    sh.pid = getpid();
    sh.name = argv[0] ? argv[0] : "sh";
    vars_import(environ);

    if (i + 1 < argc && strcmp(argv[i], "--sub") == 0) {
        state = argv[i + 1];
        i += 2;
    }
    int options_from = i;
    for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        }
        for (const char *s = argv[i] + 1; *s; s++) {
            if (*s == 'c' && i + 1 < argc)
                command = "";
            else if (*s == 'c')
                fatal("-c: the commands to run are missing");
            else if (*s == 's')
                from_stdin = 1;
            else if (*s == 'i')
                force_interactive = 1;
            else if (*s == 'l')
                login = 1;
            else if (!strchr("euxf", *s))
                fatal("-%c: no such option", *s);
        }
    }
    int options_to = i;

    const char *script = NULL;
    if (command) {
        command = argv[i++];
        if (i < argc)
            sh.name = argv[i++];
    } else if (i < argc && !from_stdin) {
        script = argv[i++];
        sh.name = script;
    }
    sh.params = argv + i;
    sh.nparams = argc - i;

    if (!var_get("PATH"))
        var_set("PATH", "/bin:/usr/bin", V_EXPORT);
    if (!var_get("PS1"))
        var_set("PS1", geteuid() == 0 ? "# " : "$ ", 0);
    if (!var_get("PS2"))
        var_set("PS2", "> ", 0);
    char *cwd = getcwd(NULL, 0);
    if (cwd)
        var_set("PWD", cwd, V_EXPORT);
    free(cwd);

    if (state)
        unparsed = take_state(state);
    sh.interactive = force_interactive || (!command && !script && isatty(0) && isatty(2));
    sh.opt_emacs = sh.interactive;
    sh.tty_fd = -1;
    signals_init();
    if (login) {
        const char *home = var_get("HOME");

        read_file("/etc/profile");
        if (home) {
            struct buf path = { 0 };

            buf_printf(&path, "%s/.profile", home);
            read_file(path.s);
            buf_free(&path);
        }
    }
    // only now, so that what was read to set the shell up is not itself traced or cut short
    for (int k = options_from; k < options_to; k++) {
        char letters[8] = { argv[k][0], 0 };
        size_t n = 1;

        for (const char *s = argv[k] + 1; *s && n < sizeof letters - 1; s++)
            if (strchr("euxf", *s))
                letters[n++] = *s;
        letters[n] = 0;
        set_options(letters);
    }

    struct input *in;
    if (command) {
        in = input_string(command);
        in->no_aliases = !unparsed;
    } else if (script) {
        int fd = open(script, O_RDONLY);

        if (fd < 0) {
            warn("%s: %s", script, strerror(errno));
            return 127;
        }
        // out of the way of the descriptors the script may name
        int keep = fcntl(fd, F_DUPFD_CLOEXEC, 10);
        if (keep >= 0) {
            close(fd);
            fd = keep;
        }
        in = input_fd(fd, 1, 0);
    } else {
        in = input_fd(0, 0, sh.interactive);
    }
    status = run_input(in);
    input_free(in);
    // after the end of input at a prompt, so that whatever comes next starts on a line of its own
    if (sh.interactive && sh.unwind != U_EXIT)
        write_all(2, "\n", 1);
    sh.status = status;
    trap_exit_run();
    jobs_exit();
    return sh.status;
}

// cc: compiles C programs on Pimix, with the compiler that the SD card carries, and links
// them with ld.
//
//   cc [-c | -E] [-o FILE] [-I DIR] [-D NAME[=VALUE]] [-U NAME] [-O[N]] [-g] [-w] [-v]
//      [-L DIR] [-l NAME] [-Wl,OPTION[,OPTION]...] FILE...
//
// FILE.c, FILE.s and FILE.S are compiled; FILE.o and FILE.a go to ld as they are. Any other
// option that begins with -f, -m, -W or -std= goes to the compiler. -v shows each command.

#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define COMPILER "/usr/lib/tcc/tcc"
#define LIBDIR "/usr/lib"

extern char **environ;

// Ordinary C, and code that reaches its data through r9 as every Pimix program does.
static const char *const compiler_options[] = {
    "-ccompat", "-fpic", "-mpic-data-is-text-relative", "-mfloat-abi=softfp", "-mfpu=fpv5-sp-d16",
    "-nostdinc", "-D__pimix__=1", "-D_POSIX_MONOTONIC_CLOCK=200112L",
};
// after the directories given with -I; the second is Pimix's, whose headers add to the C
// library's in the third with #include_next
static const char *const system_headers[] = {
    "-I" LIBDIR "/tcc/include", "-I" LIBDIR "/pimix/include", "-I/usr/include",
};

struct list {
    const char **items;
    int count;
};

static int verbose;

static void add(struct list *l, const char *item)
{
    l->items = realloc(l->items, (l->count + 2) * sizeof *l->items);
    if (!l->items) {
        fprintf(stderr, "cc: out of memory\n");
        exit(1);
    }
    l->items[l->count++] = item;
    l->items[l->count] = NULL;
}

static int run(struct list *command)
{
    pid_t pid;
    int status;

    if (verbose) {
        for (int i = 0; i < command->count; i++)
            fprintf(stderr, "%s%s", i ? " " : "", command->items[i]);
        fputc('\n', stderr);
    }
    int err = posix_spawnp(&pid, command->items[0], NULL, NULL, (char *const *)command->items, environ);
    if (err) {
        fprintf(stderr, "cc: %s: %s\n", command->items[0], strerror(err));
        if (strcmp(command->items[0], COMPILER) == 0)
            fprintf(stderr, "cc: the compiler is on the SD card that tools/mkcard makes, in /usr/lib/tcc\n");
        return 1;
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return 1;
    return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

static int has_suffix(const char *name, const char *suffix)
{
    size_t n = strlen(name), s = strlen(suffix);

    return n > s && strcmp(name + n - s, suffix) == 0;
}

static int is_source(const char *name)
{
    return has_suffix(name, ".c") || has_suffix(name, ".s") || has_suffix(name, ".S");
}

// The object file for a source compiled with -c and no -o: its name with .o, here.
static char *object_for(const char *source)
{
    const char *slash = strrchr(source, '/');
    const char *base = slash ? slash + 1 : source;
    char *object = malloc(strlen(base) + 1);

    if (!object)
        exit(1);
    strcpy(object, base);
    strcpy(strrchr(object, '.'), ".o");
    return object;
}

int main(int argc, char **argv)
{
    struct list options = { 0 }, inputs = { 0 }, linker = { 0 }, temporary = { 0 };
    const char *output = NULL;
    char mode = 'l';
    int sources = 0, failed = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *next = i + 1 < argc ? argv[i + 1] : NULL;

        if (strcmp(arg, "-c") == 0 || strcmp(arg, "-E") == 0) {
            mode = arg[1];
        } else if (strcmp(arg, "-o") == 0 && next) {
            output = argv[++i];
        } else if (strcmp(arg, "-v") == 0) {
            verbose = 1;
        } else if ((strcmp(arg, "-I") == 0 || strcmp(arg, "-D") == 0 || strcmp(arg, "-U") == 0) && next) {
            add(&options, arg);
            add(&options, argv[++i]);
        } else if (strncmp(arg, "-I", 2) == 0 || strncmp(arg, "-D", 2) == 0 || strncmp(arg, "-U", 2) == 0 ||
                   strncmp(arg, "-O", 2) == 0 || strcmp(arg, "-g") == 0 || strcmp(arg, "-w") == 0 ||
                   strncmp(arg, "-f", 2) == 0 || strncmp(arg, "-m", 2) == 0 || strncmp(arg, "-std=", 5) == 0 ||
                   (strncmp(arg, "-W", 2) == 0 && strncmp(arg, "-Wl,", 4) != 0)) {
            add(&options, arg);
        } else if ((strcmp(arg, "-L") == 0 || strcmp(arg, "-l") == 0) && next) {
            add(&inputs, arg);
            add(&inputs, argv[++i]);
        } else if (strncmp(arg, "-L", 2) == 0 || strncmp(arg, "-l", 2) == 0) {
            add(&inputs, arg);
        } else if (strncmp(arg, "-Wl,", 4) == 0) {
            char *copy = strdup(arg + 4);
            for (char *word = strtok(copy, ","); word; word = strtok(NULL, ","))
                add(&inputs, word);
        } else if (arg[0] == '-') {
            fprintf(stderr, "cc: %s is not an option cc knows\n", arg);
            return 2;
        } else {
            add(&inputs, arg);
            sources += is_source(arg);
        }
    }
    if (inputs.count == 0) {
        fprintf(stderr, "usage: cc [-c | -E] [-o FILE] [-I DIR] [-D NAME[=VALUE]] [-U NAME] [-O[N]] [-g] [-w]\n"
                        "          [-v] [-L DIR] [-l NAME] [-Wl,OPTION,...] FILE...\n");
        return 2;
    }
    if (mode != 'l' && output && sources > 1) {
        fprintf(stderr, "cc: -o with -c or -E needs a single source file\n");
        return 2;
    }

    add(&linker, "ld");
    add(&linker, "-o");
    add(&linker, output ? output : "a.out");
    add(&linker, LIBDIR "/crt0.o");

    for (int i = 0, n = 0; i < inputs.count && !failed; i++) {
        const char *input = inputs.items[i];
        struct list command = { 0 };
        char *object;

        if (strcmp(input, "-L") == 0 || strcmp(input, "-l") == 0) {
            add(&linker, input);
            add(&linker, inputs.items[++i]);
            continue;
        }
        if (!is_source(input)) {
            add(&linker, input);
            continue;
        }

        add(&command, COMPILER);
        for (size_t k = 0; k < sizeof compiler_options / sizeof *compiler_options; k++)
            add(&command, compiler_options[k]);
        for (int k = 0; k < options.count; k++)
            add(&command, options.items[k]);
        for (size_t k = 0; k < sizeof system_headers / sizeof *system_headers; k++)
            add(&command, system_headers[k]);
        add(&command, mode == 'E' ? "-E" : "-c");
        add(&command, input);
        if (mode == 'E') {
            if (output) {
                add(&command, "-o");
                add(&command, output);
            }
        } else {
            if (mode == 'c') {
                object = output ? (char *)output : object_for(input);
            } else {
                object = malloc(32);
                if (!object)
                    return 1;
                snprintf(object, 32, "/tmp/cc%d-%d.o", (int)getpid(), n++);
                add(&temporary, object);
                add(&linker, object);
            }
            add(&command, "-o");
            add(&command, object);
        }
        failed = run(&command);
        free(command.items);
    }

    if (!failed && mode == 'l') {
        add(&linker, "-lpimix");
        add(&linker, "-lc");
        add(&linker, "-ltcc1");
        add(&linker, "-lgcc");
        failed = run(&linker);
    }
    for (int i = 0; i < temporary.count; i++)
        unlink(temporary.items[i]);
    return failed;
}

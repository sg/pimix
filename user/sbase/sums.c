// The md5sum and sha*sum programs in one, which does what it is called as: apart from the sums
// themselves they are the same, and eight copies would take 130 KB more flash.

#include <string.h>

#define SUMS(DO) \
    DO("md5sum", md5sum_main) \
    DO("sha1sum", sha1sum_main) \
    DO("sha224sum", sha224sum_main) \
    DO("sha256sum", sha256sum_main) \
    DO("sha384sum", sha384sum_main) \
    DO("sha512sum", sha512sum_main) \
    DO("sha512-224sum", sha512_224sum_main) \
    DO("sha512-256sum", sha512_256sum_main)

#define DECLARE(name, function) int function(int argc, char *argv[]);
#define ENTRY(name, function)   { name, function },

SUMS(DECLARE)

static const struct {
    const char *name;
    int (*main)(int, char *[]);
} sums[] = { SUMS(ENTRY) };

int main(int argc, char *argv[])
{
    const char *slash = argc ? strrchr(argv[0], '/') : NULL;
    const char *name = slash ? slash + 1 : argc ? argv[0] : "";

    for (size_t i = 1; i < sizeof sums / sizeof sums[0]; i++) {
        if (!strcmp(name, sums[i].name))
            return sums[i].main(argc, argv);
    }
    return sums[0].main(argc, argv);
}

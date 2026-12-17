// Resolve the installation even when bin/virland is symlinked onto PATH.
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

int main(int argc, char **argv) {
    char path[PATH_MAX];
#ifdef __APPLE__
    char executable[PATH_MAX];
    uint32_t length = sizeof executable;
    if (_NSGetExecutablePath(executable, &length) != 0) return 1;
#else
    const char *executable = "/proc/self/exe";
#endif
    if (!realpath(executable, path)) {
        perror("virland: resolve executable");
        return 1;
    }
    const char *bin = dirname(path);
    char node[PATH_MAX], cli[PATH_MAX];
    if (snprintf(node, sizeof node, "%s/../lib/node", bin) >= PATH_MAX ||
        snprintf(cli, sizeof cli, "%s/../lib/virland/cli.mjs", bin) >= PATH_MAX ||
        setenv("VIRLAND_INSTALLED", "1", 1)) return 1;
#ifdef __APPLE__
    char app[PATH_MAX];
    if (snprintf(app, sizeof app, "%s/../lib/Virland Unkernel.app", bin) >= PATH_MAX ||
        setenv("VIRLAND_APP", app, 1)) return 1;
#endif
    char **args = calloc((size_t)argc + 3, sizeof *args);
    if (!args) return 1;
    args[0] = node;
    args[1] = cli;
    int next = 2;
    const char *name = basename(argv[0]);
    if (!strcmp(name, "virland-mcp")) args[next++] = "mcp";
    if (!strcmp(name, "virland-http")) args[next++] = "http";
    for (int i = 1; i < argc; i++) args[next++] = argv[i];
    execv(node, args);
    perror("virland: launch bundled Node");
    return 1;
}

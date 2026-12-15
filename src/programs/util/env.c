// env [-i] [NAME=VALUE...] [COMMAND [ARGS...]]
//
// With no COMMAND, prints the environment, one NAME=VALUE to a line.
// With one, runs it in place of env (SYS_EXEC) with the environment
// env was given, changed by the NAME=VALUE arguments; -i starts from
// an empty one instead. There is no -u, -0 or -C.
//
// Exit status: COMMAND's; 127 if it was not found, 126 if it could not
// be started; 125 for a bad command line or an environment too big.
#include "ulib.h"

static const char* env[ENV_MAX + 1];
static int n;

// Puts NAME=VALUE in env, in place of an entry for the same NAME.
static int set(const char* kv) {
    size_t len = (size_t)(strchr(kv, '=') - kv) + 1;
    for (int i = 0; i < n; i++)
        if (!strncmp(env[i], kv, len)) {
            env[i] = kv;
            return 0;
        }
    if (n == ENV_MAX) return -1;
    env[n++] = kv;
    return 0;
}

int main(int argc, char** argv) {
    int a = 1;
    int clear = 0;
    for (; a < argc && argv[a][0] == '-' && argv[a][1]; a++) {
        if (!strcmp(argv[a], "--")) { a++; break; }
        if (!strcmp(argv[a], "-i")) { clear = 1; continue; }
        dprintf(STDERR_FILENO, "env: unknown option %s\nusage: env [-i] [NAME=VALUE...] [COMMAND [ARGS...]]\n", argv[a]);
        return 125;
    }
    if (a < argc && !strcmp(argv[a], "-")) { clear = 1; a++; }  // POSIX's old spelling of -i
    for (char** e = environ; !clear && e && *e; e++)
        if (strchr(*e, '=') && set(*e)) goto too_big;
    for (; a < argc && strchr(argv[a], '='); a++)
        if (set(argv[a])) goto too_big;
    env[n] = 0;
    if (a == argc) {
        for (int i = 0; i < n; i++) printf("%s\n", env[i]);
        return 0;
    }
    int r = sys_exec_env(argv[a], (const char* const*)argv + a, env);
    dprintf(STDERR_FILENO, "env: %s: %s\n", argv[a], strerror(r));
    return r == -ENOENT ? 127 : r == -E2BIG ? 125 : 126;
too_big:
    dprintf(STDERR_FILENO, "env: more than %d variables\n", ENV_MAX);
    return 125;
}

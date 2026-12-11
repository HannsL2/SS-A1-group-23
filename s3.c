#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#define _XOPEN_SOURCE 700
#include "s3.h"
#include "jobs.h"
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <setjmp.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

void construct_shell_prompt(void)
{
    // On macOS, getcwd allocates enough space for the full physical path.
    char *cwd = getcwd(NULL, 0);
    if (cwd != NULL) {
        printf("[%s s3]$ ", cwd);
        free(cwd);
    } else {
        fputs("[? s3]$ ", stdout);
    }
    fflush(stdout);
}

int open_current_directory(void)
{
#ifdef O_SEARCH
    int fd = open(".", O_SEARCH | O_DIRECTORY | O_CLOEXEC);
#elif defined(O_PATH)
    int fd = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
#else
    int fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    // A pipeline may replace any standard stream, even one closed at startup.
    if (fd >= 0 && fd <= STDERR_FILENO) {
        int history_fd = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(fd);
        return history_fd;
    }
    return fd;
}

int run_cd(char *args[], int argsc, int *previous_fd)
{
    if (argsc > 2) {
        fputs("cd: too many arguments\n", stderr);
        return 1;
    }
    const char *target = args[ARG_1];
    bool use_previous = target != NULL && strcmp(target, "-") == 0;
    if (target == NULL) {
        target = getenv("HOME");
        if (target == NULL || target[0] == '\0') {
            fputs("cd: HOME is unset or empty\n", stderr);
            return 1;
        }
    } else if (use_previous && *previous_fd < 0) {
        fputs("cd: previous directory unavailable\n", stderr);
        return 1;
    }

    int departing_fd = open_current_directory();
    int result = use_previous ? fchdir(*previous_fd) : chdir(target);
    if (result == -1) {
        perror("cd");
        if (departing_fd >= 0) {
            close(departing_fd);
        }
        return 1;
    }

    // If opening the directory we left failed, -1 clears the older history.
    if (*previous_fd >= 0) {
        close(*previous_fd);
    }
    *previous_fd = departing_fd;
    return 0;
}

bool read_command_line(char line[])
{
    construct_shell_prompt();
    size_t length = 0;
    bool too_long = false;
    // Leave the next foreground program's input unread, even on a pipe.
    for (;;) {
        if (jobs_wait_for_input() < 0) {
            perror("s3: wait for input");
            exit(1);
        }
        char byte;
        ssize_t count = read(STDIN_FILENO, &byte, 1);
        if (count < 0 && errno == EIO) {
            // A blocked Linux PTY read can report EIO when its master closes.
            struct pollfd input = {.fd = STDIN_FILENO};
            int ready = poll(&input, 1, 0);
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready > 0 && (input.revents & POLLHUP)) {
                count = 0;
            } else {
                errno = EIO;
            }
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("s3: read");
            exit(1);
        }
        if (count == 0 && length == 0) {
            exit(0);
        }
        if (count == 0 || byte == '\n') {
            break;
        }
        if (length < MAX_LINE - 1) {
            line[length++] = byte;
        } else {
            too_long = true;  // Drain through newline or EOF before dispatching anything.
        }
    }
    if (too_long) {
        fputs("s3: command exceeds input limit\n", stderr);
        return false;
    }
    line[length] = '\0';
    return true;
}

typedef enum { ARGUMENT, INPUT_FILE, OUTPUT_FILE, APPEND_FILE } WordKind;

// Consume optional whitespace and the redirection operator introducing the next word.
static WordKind word_kind(char **cursor)
{
    char *p = *cursor + strspn(*cursor, " \t");
    WordKind kind = ARGUMENT;
    if (*p == '<') {
        kind = INPUT_FILE;
        p++;
    } else if (*p == '>') {
        p++;
        kind = OUTPUT_FILE;
        if (*p == '>') {
            kind = APPEND_FILE;
            p++;
        }
    }
    *cursor = p + strspn(p, " \t");
    return kind;
}

// run_batch has already matched quotes. Keep them intact for globbing and filenames.
static char *word_end(char *p)
{
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '<' && *p != '>') {
        if (*p == '\'' || *p == '"') {
            p = strchr(p + 1, *p);
        }
        p++;
    }
    return p;
}

// Unquote text in place. If requested, also build the pattern for glob(3).
// Every literal byte needs at most one escape in the pattern.
static bool unquote_word(char *text, char *pattern)
{
    char *out = text;
    char quote = '\0';
    bool active = false;
    for (const char *p = text; *p != '\0'; p++) {
        char c = *p;
        if (quote == '\0' && (c == '\'' || c == '"')) {
            quote = c;
            continue;
        }
        if (c == quote) {
            quote = '\0';
            continue;
        }
        bool wildcard = c == '*' || c == '?';
        if (wildcard && quote == '\0') {
            active = true;
        }
        if (pattern != NULL) {
            if ((wildcard && quote != '\0') || c == '[' || c == ']' || c == '\\') {
                *pattern++ = '\\';
            }
            *pattern++ = c;
        }
        *out++ = c;
    }
    *out = '\0';
    if (pattern != NULL) {
        *pattern = '\0';
    }
    return active;
}

static bool add_redirection(Stage *stage, WordKind kind, char *filename)
{
    int stream = kind == INPUT_FILE ? STDIN_FILENO : STDOUT_FILENO;
    for (size_t i = 0; i < stage->redirection_count; i++) {
        if (stage->redirections[i].stream == stream) {
            fputs("s3: syntax error: duplicate redirection for the same stream\n", stderr);
            return false;
        }
    }
    int flags = O_RDONLY;
    if (stream == STDOUT_FILENO) {
        flags = O_WRONLY | O_CREAT | (kind == APPEND_FILE ? O_APPEND : O_TRUNC);
    }
    unquote_word(filename, NULL);
    stage->redirections[stage->redirection_count++] = (Redirection){filename, stream, flags};
    return true;
}

bool parse_stage(StageText input, Stage *stage, bool standalone)
{
    bool group = input.after_group != NULL;
    char *cursor = group ? input.after_group : input.text;
    if (group) {
        stage->kind = SUBSHELL;
        stage->args[stage->argsc++] = input.text;
    }

    size_t tokens = 0;
    WordKind kind = word_kind(&cursor);
    while (*cursor != '\0' || kind != ARGUMENT) {
        char *word = cursor;
        char *end = word_end(word);
        if (end == word) {
            fputs("s3: syntax error: expected a filename after redirection\n", stderr);
            return false;
        }
        if (kind == ARGUMENT && (*end == '<' || *end == '>') &&
            word + strspn(word, "0123456789") == end) {
            fputs("s3: syntax error: numbered redirection is unsupported\n", stderr);
            return false;
        }
        // Read the next operator before terminating a word such as "x" in "x>out".
        cursor = end;
        WordKind next = word_kind(&cursor);
        *end = '\0';
        tokens += kind == ARGUMENT ? 1 : 2;
        if (tokens >= MAX_ARGS) {
            fputs("s3: too many tokens in command\n", stderr);
            return false;
        }
        if (kind != ARGUMENT) {
            if (!add_redirection(stage, kind, word)) {
                return false;
            }
        } else if (group) {
            fputs("s3: expected a file redirection or a separator after ')'\n", stderr);
            return false;
        } else {
            stage->args[stage->argsc++] = word;
        }
        kind = next;
    }
    stage->args[stage->argsc] = NULL;
    if (group) {
        return true;
    }
    if (stage->argsc == 0) {
        if (stage->redirection_count != 0) {
            fputs("s3: syntax error: redirection without a command\n", stderr);
            return false;
        }
        if (!standalone) {
            fputs("s3: syntax error: empty pipeline stage\n", stderr);
        }
        return standalone;
    }

    stage->kind = EXTERNAL_COMMAND;
    return true;
}

struct GlobMatches {
    glob_t paths;
    struct GlobMatches *next;
};

void free_stage_matches(Stage *stage)
{
    while (stage->matches != NULL) {
        struct GlobMatches *set = stage->matches;
        stage->matches = set->next;
        globfree(&set->paths);
        free(set);
    }
}

static bool append_arguments(Stage *stage, char *const values[], size_t count)
{
    if (count > (size_t)(MAX_ARGS - 1 - stage->argsc)) {
        fputs("s3: too many arguments after pathname expansion\n", stderr);
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        stage->args[stage->argsc++] = values[i];
    }
    return true;
}

static bool expand_word(Stage *stage, char *text)
{
    char pattern[2 * MAX_LINE];
    if (!unquote_word(text, pattern)) {
        return append_arguments(stage, &text, 1);
    }

    // Each original pattern owns a sorted result. Keep the strings alive through exec.
    struct GlobMatches *set = calloc(1, sizeof *set);
    if (set == NULL) {
        perror("s3: pathname expansion");
        return false;
    }
    set->next = stage->matches;
    stage->matches = set;
    int result = glob(pattern, 0, NULL, &set->paths);
    if (result == GLOB_NOMATCH) {
        return append_arguments(stage, &text, 1);
    }
    if (result != 0) {
        fprintf(stderr, "s3: pathname expansion failed for %s\n", text);
        return false;
    }
    return append_arguments(stage, set->paths.gl_pathv, set->paths.gl_pathc);
}

bool expand_stage_arguments(Stage *stage)
{
    if (stage->kind == SUBSHELL) {
        return true;  // Its child expands the raw body in its own working directory.
    }
    char *original[MAX_ARGS];
    int count = stage->argsc;
    memcpy(original, stage->args, (size_t)count * sizeof *original);
    stage->argsc = 0;
    for (int i = 0; i < count; i++) {
        if (!expand_word(stage, original[i])) {
            return false;
        }
    }
    stage->args[stage->argsc] = NULL;
    const char *name = stage->args[0];
    if (strcmp(name, "cd") == 0) {
        stage->kind = BUILTIN_CD;
    } else if (strcmp(name, "exit") == 0) {
        stage->kind = BUILTIN_EXIT;
    } else if (strcmp(name, "jobs") == 0 || strcmp(name, "fg") == 0 || strcmp(name, "bg") == 0) {
        stage->kind = BUILTIN_JOB;
    } else {
        stage->kind = EXTERNAL_COMMAND;
    }
    return true;
}

// Consume fd even on error. An open or pipe can already have installed it on stream.
bool connect_stream(int fd, int stream)
{
    if (fd == stream) {
        return true;
    }
    int result;
    do {
        result = dup2(fd, stream);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        perror("dup2");
    }
    close(fd);
    return result >= 0;
}

// Only the interactive parent installs this handler, for redirection setup alone.
static volatile sig_atomic_t redirection_interrupted;
static volatile sig_atomic_t opening_file;
static sigjmp_buf open_recovery;

static void interrupt_redirection(int sig)
{
    (void)sig;
    redirection_interrupted = 1;
    if (opening_file) {
        opening_file = 0;
        siglongjmp(open_recovery, 1);
    }
}

static int open_for_interactive_builtin(const Redirection *redirection)
{
    // open() takes the lowest free fd. Reserve that slot so cancellation can
    // close it even if SIGINT arrives just as a successful open returns.
    int slot = dup(STDIN_FILENO);
    if (slot < 0) {
        return -1;
    }
    if (sigsetjmp(open_recovery, 1) == 0) {
        opening_file = 1;
        // A signal between redirections must also cancel the next blocking open.
        if (!redirection_interrupted) {
            close(slot);
            int fd = open(redirection->path, redirection->flags, 0666);
            opening_file = 0;
            return fd;
        }
    }
    opening_file = 0;
    close(slot);
    errno = EINTR;
    return -1;
}

static bool apply_redirection(const Redirection *redirection, bool interruptible)
{
    int fd = interruptible ? open_for_interactive_builtin(redirection)
                           : open(redirection->path, redirection->flags, 0666);
    if (fd < 0) {
        if (!interruptible || !redirection_interrupted) {
            fprintf(stderr, "s3: open: %s: %s\n", redirection->path, strerror(errno));
        }
        return false;
    }
    return connect_stream(fd, redirection->stream);
}

int run_parent_builtin(Stage *stage, int *previous_fd)
{
    bool interruptible = jobs_interactive() && stage->redirection_count > 0;
    struct sigaction previous_action;
    if (interruptible) {
        struct sigaction action = {.sa_handler = interrupt_redirection};
        sigemptyset(&action.sa_mask);
        redirection_interrupted = 0;
        if (sigaction(SIGINT, &action, &previous_action) < 0) {
            perror("s3: catch redirection interrupt");
            return 1;
        }
    }
    int backups[2];
    size_t saved = 0;
    for (size_t i = 0; i < stage->redirection_count; i++) {
        const Redirection *redirection = &stage->redirections[i];
        // Backups must not occupy a closed standard stream.
        int backup = fcntl(redirection->stream, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (backup < 0 && errno != EBADF) {
            perror("s3: save stream");
            break;
        }
        if (!apply_redirection(redirection, interruptible)) {
            if (backup >= 0) {
                close(backup);
            }
            break;
        }
        backups[saved++] = backup;
    }
    int status = 1;
    bool ready = saved == stage->redirection_count;
    if (interruptible) {
        // End the cancellation scope before cd changes cwd or fg hands off the tty.
        if (sigaction(SIGINT, &previous_action, NULL) < 0) {
            perror("s3: restore interrupt disposition");
            ready = false;
        }
        if (redirection_interrupted) {
            fputs("s3: redirection interrupted\n", stderr);
            status = 128 + SIGINT;
            ready = false;
        }
    }
    if (ready) {
        if (stage->kind == BUILTIN_EXIT) {
            exit(0);
        }
        if (stage->kind == BUILTIN_JOB) {
            status = jobs_builtin(stage->argsc, stage->args);
        } else {
            status = run_cd(stage->args, stage->argsc, previous_fd);
        }
    }
    while (saved > 0) {
        saved--;
        int stream = stage->redirections[saved].stream;
        if (backups[saved] < 0) {
            close(stream);  // This stream was closed on entry.
        } else if (!connect_stream(backups[saved], stream)) {
            status = 1;
        }
    }
    return status;
}

static char *shell_executable;

bool init_shell_executable(void)
{
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    char *path = malloc(size);
    if (path == NULL) {
        perror("s3: executable path");
        return false;
    }
    if (_NSGetExecutablePath(path, &size) != 0) {
        free(path);
        fputs("s3: could not locate the shell executable\n", stderr);
        return false;
    }
    shell_executable = realpath(path, NULL);
    free(path);
#elif defined(__linux__)
    static char path[] = "/proc/self/exe";
    if (access(path, X_OK) < 0) {
        perror("s3: executable path");
        return false;
    }
    shell_executable = path;
#else
    fputs("s3: executable lookup is unsupported on this platform\n", stderr);
    return false;
#endif

    if (shell_executable == NULL) {
        perror("s3: executable path");
        return false;
    }
    return true;
}

static _Noreturn void exec_subshell(char *body, int previous_fd)
{
    // Keep history across this exec. The new shell sets close-on-exec again.
    if (previous_fd >= 0) {
        int flags = fcntl(previous_fd, F_GETFD);
        if (flags < 0 || fcntl(previous_fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
            perror("s3: inherit subshell history");
            _exit(1);
        }
    }

    char descriptor[32];
    snprintf(descriptor, sizeof descriptor, "%d", previous_fd);
    char *arguments[] = {
        shell_executable, "--subshell", descriptor, body, NULL
    };
    execvp(shell_executable, arguments);
    perror("s3: subshell exec");
    _exit(127);
}

bool restore_history(const char *argument, int *previous_fd)
{
    if (strcmp(argument, "-1") == 0) {
        *previous_fd = -1;
        return true;
    }

    char *end;
    errno = 0;
    long descriptor = strtol(argument, &end, 10);
    if (argument[0] < '0' || argument[0] > '9' || *end != '\0' ||
        errno == ERANGE || descriptor > INT_MAX) {
        fputs("s3: invalid subshell directory descriptor\n", stderr);
        return false;
    }

    struct stat information;
    if (fstat((int)descriptor, &information) < 0) {
        perror("s3: restore subshell history");
        return false;
    }
    if (!S_ISDIR(information.st_mode)) {
        fputs("s3: subshell history is not a directory\n", stderr);
        return false;
    }
    int flags = fcntl((int)descriptor, F_GETFD);
    if (flags < 0 || fcntl((int)descriptor, F_SETFD, flags | FD_CLOEXEC) < 0) {
        perror("s3: protect subshell history");
        return false;
    }
    *previous_fd = (int)descriptor;
    return true;
}

_Noreturn void execute_child(Stage *stage, int previous_fd)
{
    // File redirection overrides the pipe connection for that stream.
    for (size_t i = 0; i < stage->redirection_count; i++) {
        if (!apply_redirection(&stage->redirections[i], false)) {
            _exit(1);
        }
    }
    if (stage->kind == SUBSHELL) {
        exec_subshell(stage->args[0], previous_fd);
    }
    if (stage->kind == BUILTIN_CD) {
        _exit(run_cd(stage->args, stage->argsc, &previous_fd));
    }
    if (stage->kind == BUILTIN_EXIT) {
        _exit(0);
    }
    if (stage->kind == BUILTIN_JOB) {
        _exit(jobs_builtin(stage->argsc, stage->args));
    }
    execvp(stage->args[0], stage->args);
    fprintf(stderr, "s3: execvp %s: %s\n", stage->args[0], strerror(errno));
    _exit(1);
}

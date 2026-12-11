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

// Prints the prompt, e.g. [/home/me s3]$
void construct_shell_prompt(void)
{
    // getcwd(NULL, 0) mallocs a big enough buffer for us
    char *cwd = getcwd(NULL, 0);
    if (cwd != NULL) {
        printf("[%s s3]$ ", cwd);
        free(cwd);
    } else {
        fputs("[? s3]$ ", stdout);
    }
    fflush(stdout);
}

// Opens the current folder as an fd. This is how we remember the dir for cd -
int open_current_directory(void)
{
#ifdef O_SEARCH
    int fd = open(".", O_SEARCH | O_DIRECTORY | O_CLOEXEC);
#elif defined(O_PATH)
    int fd = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
#else
    int fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    // keep it off fds 0-2, a pipe or redirect might need those later
    if (fd >= 0 && fd <= STDERR_FILENO) {
        int history_fd = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(fd);
        return history_fd;
    }
    return fd;
}

// cd, cd <dir> and cd -
int run_cd(char *args[], int argsc, int *previous_fd)
{
    if (argsc > 2) {
        fputs("cd: too many arguments\n", stderr);
        return 1;
    }
    char *target = args[ARG_1];
    bool use_previous = target != NULL && strcmp(target, "-") == 0;
    if (target == NULL) {
        target = getenv("HOME");  // plain cd goes home
        if (target == NULL || target[0] == '\0') {
            fputs("cd: HOME is unset or empty\n", stderr);
            return 1;
        }
    } else if (use_previous && *previous_fd < 0) {
        fputs("cd: previous directory unavailable\n", stderr);
        return 1;
    }

    int departing_fd = open_current_directory();  // remember where we're leaving from
    int result;
    if (use_previous) {
        result = fchdir(*previous_fd);  // cd -
    } else {
        result = chdir(target);
    }
    if (result == -1) {
        perror("cd");
        if (departing_fd >= 0) {
            close(departing_fd);
        }
        return 1;
    }

    // swap in the new previous dir (-1 if it couldn't be opened)
    if (*previous_fd >= 0) {
        close(*previous_fd);
    }
    *previous_fd = departing_fd;
    return 0;
}

// Reads one line from stdin, a byte at a time.
// Returns false if the line was too long
bool read_command_line(char line[])
{
    construct_shell_prompt();
    int length = 0;
    bool too_long = false;
    // one byte at a time so we never eat input meant for the next program
    while (1) {
        if (jobs_wait_for_input() < 0) {
            perror("s3: wait for input");
            exit(1);
        }
        char byte;
        int count = read(STDIN_FILENO, &byte, 1);
        if (count < 0 && errno == EIO) {
            // on Linux a closed terminal can give EIO, treat that as EOF
            struct pollfd input;
            input.fd = STDIN_FILENO;
            input.events = 0;
            input.revents = 0;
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
            exit(0);  // Ctrl-D on an empty line
        }
        if (count == 0 || byte == '\n') {
            break;
        }
        if (length < MAX_LINE - 1) {
            line[length] = byte;
            length++;
        } else {
            too_long = true;  // keep reading to the newline, then throw it all away
        }
    }
    if (too_long) {
        fputs("s3: command exceeds input limit\n", stderr);
        return false;
    }
    line[length] = '\0';
    return true;
}

typedef enum { ARGUMENT, INPUT_FILE, OUTPUT_FILE, APPEND_FILE } WordKind;  // what the next word is

// Skips spaces and any < > >> in front of the next word, and says which it was
WordKind word_kind(char **cursor)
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

// Finds where a word ends. Quotes stay in for now (globbing needs them)
char *word_end(char *p)
{
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '<' && *p != '>') {
        if (*p == '\'' || *p == '"') {
            p = strchr(p + 1, *p);
        }
        p++;
    }
    return p;
}

// Strips the quotes out of a word. If pattern isn't NULL, also builds the glob
// pattern, escaping anything that should match literally.
// Returns true if there's an unquoted * or ?
bool unquote_word(char *text, char *pattern)
{
    char *out = text;
    char quote = '\0';
    bool active = false;
    for (char *p = text; *p != '\0'; p++) {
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
            active = true;  // a real wildcard, so we need to glob
        }
        if (pattern != NULL) {
            if ((wildcard && quote != '\0') || c == '[' || c == ']' || c == '\\') {
                *pattern++ = '\\';  // escape it so glob takes it literally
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

// Saves a < > or >> for this stage. Max one input and one output
bool add_redirection(Stage *stage, WordKind kind, char *filename)
{
    int stream = STDOUT_FILENO;
    if (kind == INPUT_FILE) {
        stream = STDIN_FILENO;
    }
    for (int i = 0; i < stage->redirection_count; i++) {
        if (stage->redirections[i].stream == stream) {
            fputs("s3: syntax error: duplicate redirection for the same stream\n", stderr);
            return false;
        }
    }
    int flags = O_RDONLY;
    if (stream == STDOUT_FILENO) {
        if (kind == APPEND_FILE) {
            flags = O_WRONLY | O_CREAT | O_APPEND;  // >>
        } else {
            flags = O_WRONLY | O_CREAT | O_TRUNC;   // >
        }
    }
    unquote_word(filename, NULL);
    Redirection *r = &stage->redirections[stage->redirection_count];
    r->path = filename;
    r->stream = stream;
    r->flags = flags;
    stage->redirection_count++;
    return true;
}

// Splits one stage into args and redirects. Doesn't run anything yet
bool parse_command(StageText input, Stage *stage, bool standalone)
{
    bool group = input.after_group != NULL;
    char *cursor = input.text;
    if (group) {
        cursor = input.after_group;  // only redirects can come after the ')'
    }
    if (group) {
        stage->kind = SUBSHELL;
        stage->args[stage->argsc] = input.text;  // args[0] holds the group body
        stage->argsc++;
    }

    int tokens = 0;
    WordKind kind = word_kind(&cursor);
    while (*cursor != '\0' || kind != ARGUMENT) {
        char *word = cursor;
        char *end = word_end(word);
        if (end == word) {
            fputs("s3: syntax error: expected a filename after redirection\n", stderr);
            return false;
        }
        if (kind == ARGUMENT && (*end == '<' || *end == '>') &&
            word + strspn(word, "0123456789") == end) {  // word is all digits, like 2 in 2>file
            fputs("s3: syntax error: numbered redirection is unsupported\n", stderr);
            return false;
        }
        // check what comes next before ending the word, e.g. "x" in "x>out"
        cursor = end;
        WordKind next = word_kind(&cursor);
        *end = '\0';
        if (kind == ARGUMENT) {
            tokens += 1;
        } else {
            tokens += 2;  // a redirect counts as 2 (operator + file)
        }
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
            stage->args[stage->argsc] = word;
            stage->argsc++;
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

// glob results for a stage, kept in a list so we can free them later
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

// Adds args to the stage, making sure we don't go past MAX_ARGS
bool append_arguments(Stage *stage, char *values[], int count)
{
    if (count > MAX_ARGS - 1 - stage->argsc) {
        fputs("s3: too many arguments after pathname expansion\n", stderr);
        return false;
    }
    for (int i = 0; i < count; i++) {
        stage->args[stage->argsc] = values[i];
        stage->argsc++;
    }
    return true;
}

// Expands one word. No wildcard or no matches -> the word is used as it is
bool expand_word(Stage *stage, char *text)
{
    char pattern[2 * MAX_LINE];
    if (!unquote_word(text, pattern)) {
        return append_arguments(stage, &text, 1);
    }

    // glob gives sorted names. Keep them alive until exec
    struct GlobMatches *set = calloc(1, sizeof(struct GlobMatches));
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
    return append_arguments(stage, set->paths.gl_pathv, (int)set->paths.gl_pathc);
}

// Expands every arg in the stage, then works out if it's a builtin
bool expand_stage_arguments(Stage *stage)
{
    if (stage->kind == SUBSHELL) {
        return true;  // the child shell expands this itself, in its own dir
    }
    char *original[MAX_ARGS];
    int count = stage->argsc;
    for (int i = 0; i < count; i++) {
        original[i] = stage->args[i];  // copy the args, the list gets rebuilt below
    }
    stage->argsc = 0;
    for (int i = 0; i < count; i++) {
        if (!expand_word(stage, original[i])) {
            return false;
        }
    }
    stage->args[stage->argsc] = NULL;
    char *name = stage->args[0];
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

// dup2 fd onto stream (0 or 1) and close the original.
// fd always gets closed, even if dup2 fails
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

// Ctrl-C while a builtin is opening its redirect files (e.g. stuck on a FIFO).
// Only the interactive shell uses this
static volatile sig_atomic_t redirection_interrupted;
static volatile sig_atomic_t opening_file;
static sigjmp_buf open_recovery;

void interrupt_redirection(int sig)
{
    (void)sig;
    redirection_interrupted = 1;
    if (opening_file) {
        opening_file = 0;
        siglongjmp(open_recovery, 1);  // jump out of the stuck open()
    }
}

int open_for_interactive_builtin(Redirection *redirection)
{
    // open() uses the lowest free fd, so grab that slot first. Then if Ctrl-C
    // lands right as open() finishes, we still know which fd to close
    int slot = dup(STDIN_FILENO);
    if (slot < 0) {
        return -1;
    }
    if (sigsetjmp(open_recovery, 1) == 0) {
        opening_file = 1;
        // if Ctrl-C already came between redirects, don't even try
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

// Opens one redirect file and puts it on stdin/stdout
bool apply_redirection(Redirection *redirection, bool interruptible)
{
    int fd;
    if (interruptible) {
        fd = open_for_interactive_builtin(redirection);
    } else {
        fd = open(redirection->path, redirection->flags, 0666);
    }
    if (fd < 0) {
        if (!interruptible || !redirection_interrupted) {
            fprintf(stderr, "s3: open: %s: %s\n", redirection->path, strerror(errno));
        }
        return false;
    }
    return connect_stream(fd, redirection->stream);
}

// Runs cd / exit / jobs / fg / bg in the shell itself (not in a child),
// with any redirects applied and then undone afterwards
int run_parent_builtin(Stage *stage, int *previous_fd)
{
    bool interruptible = jobs_interactive() && stage->redirection_count > 0;
    struct sigaction previous_action;
    if (interruptible) {
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_handler = interrupt_redirection;
        sigemptyset(&action.sa_mask);
        redirection_interrupted = 0;
        if (sigaction(SIGINT, &action, &previous_action) < 0) {
            perror("s3: catch redirection interrupt");
            return 1;
        }
    }
    int backups[2];
    int saved = 0;
    for (int i = 0; i < stage->redirection_count; i++) {
        Redirection *redirection = &stage->redirections[i];
        // back up the old stream so we can put it back (kept off fds 0-2)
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
        backups[saved] = backup;
        saved++;
    }
    int status = 1;
    bool ready = saved == stage->redirection_count;
    if (interruptible) {
        // put the old Ctrl-C handler back before cd or fg actually run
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
    // undo the redirects, last one first
    while (saved > 0) {
        saved--;
        int stream = stage->redirections[saved].stream;
        if (backups[saved] < 0) {
            close(stream);  // it was closed before we started, so close it again
        } else if (!connect_stream(backups[saved], stream)) {
            status = 1;
        }
    }
    return status;
}

static char *shell_executable;  // path to our own s3, for starting subshells

// Finds our own executable so subshells can run another copy of s3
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
    static char path[] = "/proc/self/exe";  // Linux: always points at us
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

// Child side of a ( ) group: run s3 --subshell <history fd> <body>
void exec_subshell(char *body, int previous_fd)
{
    // let the cd - fd survive the exec (the new shell turns close-on-exec back on)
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

// Subshell start-up: take over the cd - fd passed in by the parent
bool restore_history(char *argument, int *previous_fd)
{
    if (strcmp(argument, "-1") == 0) {  // parent had no history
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

// Child side of a stage: apply the redirects, then run the command
void child_with_redirection(Stage *stage, int previous_fd)
{
    // a file redirect wins over the pipe for that stream
    for (int i = 0; i < stage->redirection_count; i++) {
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
    execvp(stage->args[0], stage->args);  // only comes back if it failed
    fprintf(stderr, "s3: execvp %s: %s\n", stage->args[0], strerror(errno));
    _exit(1);
}

#include "s3.h"
#include "jobs.h"
#include <locale.h>

// Group leaders must survive until every stage has joined. A non-interactive
// pipeline also needs a gate if an early subshell could fork before setup fails.
static bool needs_launch_gate(const Stage stages[], size_t count, bool grouped)
{
    if (grouped) {
        return true;
    }
    for (size_t i = 0; i + 1 < count; i++) {
        if (stages[i].kind == SUBSHELL) {
            return true;
        }
    }
    return false;
}

// EOF means every writer has closed its copy. No signal handler owns these fds.
static bool wait_for_close(int reader)
{
    char byte;
    ssize_t result;
    do {
        result = read(reader, &byte, 1);
    } while (result < 0 && errno == EINTR);
    close(reader);
    if (result < 0) {
        perror("s3: launch gate");
    }
    return result == 0;
}

typedef struct {
    int release[2];  // The parent releases every stage after setup.
    int ready[2];    // Children acknowledge their signal dispositions before any tty handoff.
} LaunchGate;

static void join_job(pid_t pgid, const LaunchGate *gate)
{
    if (pgid >= 0 && setpgid(0, pgid) < 0) {
        perror("s3: child setpgid");
        _exit(1);
    }
    jobs_child_signals();
    if (gate->ready[0] >= 0) {
        close(gate->ready[0]);
        close(gate->ready[1]);  // We can now receive terminal-generated signals.
    }
    if (gate->release[0] >= 0) {
        close(gate->release[1]);
        if (!wait_for_close(gate->release[0])) {
            _exit(1);
        }
    }
}

static _Noreturn void start_stage(Stage *stage, int previous_fd, int input,
                                  int next[2], bool null_input)
{
    if (next[0] >= 0) {
        // An unused pipe end can itself be fd 0 if stdin was closed.
        close(next[0]);
    }
    if (null_input) {
        input = open("/dev/null", O_RDONLY);
        if (input < 0) {
            perror("s3: /dev/null");
            _exit(1);
        }
    }
    if (input >= 0 && !connect_stream(input, STDIN_FILENO)) {
        _exit(1);
    }
    if (next[1] >= 0 && !connect_stream(next[1], STDOUT_FILENO)) {
        _exit(1);
    }
    execute_child(stage, previous_fd);
}

static int launch_pipeline(Stage stages[], size_t count, int previous_fd,
                           bool background, const char *command)
{
    jobs_reap();
    bool grouped = jobs_group_pipeline(background);
    bool null_input = background && !jobs_interactive();
    LaunchGate gate = {.release = {-1, -1}, .ready = {-1, -1}};
    if (needs_launch_gate(stages, count, grouped) && pipe(gate.release) < 0) {
        perror("pipe");
        return 1;
    }
    if (jobs_interactive() && pipe(gate.ready) < 0) {
        perror("pipe");
        close(gate.release[0]);
        close(gate.release[1]);
        return 1;
    }
    Job *job = jobs_new(command, count);
    int input = -1;
    pid_t pgid = 0;
    bool complete = job != NULL;
    for (size_t i = 0; complete && i < count; i++) {
        int next[2] = {-1, -1};
        if (i + 1 < count && pipe(next) < 0) {
            perror("pipe");
            complete = false;
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            join_job(grouped ? pgid : -1, &gate);
            start_stage(&stages[i], previous_fd, input, next, null_input && i == 0);
        }
        if (pid < 0) {
            perror("fork");
            complete = false;
        } else {
            jobs_add_child(job, pid, stages[i].kind == SUBSHELL);
            if (grouped) {
                if (pgid == 0) {
                    pgid = pid;
                }
                // Either side of fork may run first. The gate prevents exec
                // until the parent has verified the group and handed off the tty.
                if (setpgid(pid, pgid) < 0) {
                    perror("s3: setpgid");
                    complete = false;
                }
            }
        }
        if (input >= 0) {
            close(input);
        }
        if (next[1] >= 0) {
            close(next[1]);  // The parent must not keep a downstream reader from EOF.
        }
        input = next[0];
    }
    if (input >= 0) {
        close(input);
    }
    if (gate.release[0] >= 0) {
        close(gate.release[0]);
    }
    if (gate.ready[0] >= 0) {
        close(gate.ready[1]);
        if (complete) {
            // Handing off sooner could discard Ctrl-C or Ctrl-Z in a child
            // that still has the shell's ignored signal dispositions.
            complete = wait_for_close(gate.ready[0]);
        } else {
            close(gate.ready[0]);
        }
    }
    if (!complete) {
        if (job != NULL) {
            jobs_abort(job, pgid);
        }
        if (gate.release[1] >= 0) {
            close(gate.release[1]);
        }
        return 1;
    }
    return jobs_start(job, pgid, background, &gate.release[1]);
}

// A NULL history pointer selects syntax checking without execution.
static int run_batch(char *line, int *previous_fd, StageText scratch[]);

static int run_item(StageText stage_text[], size_t count, int *previous_fd,
                    bool background, const char *command)
{
    Stage *stages = calloc(count, sizeof *stages);
    if (stages == NULL) {
        perror("calloc");
        return 1;
    }
    int status = 0;
    for (size_t i = 0; i < count; i++) {
        if (!parse_stage(stage_text[i], &stages[i], count == 1)) {
            status = 2;
            break;
        }
    }
    // A malformed body must not truncate a file on the group or a sibling stage.
    // All stage boundaries have been consumed, so nested scans can reuse stage_text.
    for (size_t i = 0; status == 0 && i < count; i++) {
        if (stages[i].kind == SUBSHELL) {
            char *body = strdup(stages[i].args[0]);
            if (body == NULL) {
                perror("strdup");
                status = 1;
            } else {
                status = run_batch(body, NULL, stage_text);
                free(body);
            }
        }
    }
    // Expand all stages before opening files or starting any part of the pipeline.
    for (size_t i = 0; previous_fd != NULL && status == 0 && i < count; i++) {
        if (!expand_stage_arguments(&stages[i])) {
            status = 1;
        }
    }
    if (status == 0 && previous_fd != NULL) {
        if (!background && count == 1 && stages[0].kind != EXTERNAL_COMMAND &&
            stages[0].kind != SUBSHELL) {
            status = run_parent_builtin(&stages[0], previous_fd);
        } else {
            status = launch_pipeline(stages, count, *previous_fd, background, command);
        }
    }
    for (size_t i = 0; i < count; i++) {
        free_stage_matches(&stages[i]);
    }
    free(stages);
    return status;
}

static int run_batch(char *line, int *previous_fd, StageText stages[])
{
    // Tokenisation writes NULs over separators and quotes. Keep the original
    // pipeline spelling for the job listing, including any parenthesised stages.
    char original[MAX_LINE];
    if (previous_fd != NULL) {
        strcpy(original, line);
    }
    char *item_start = line;
    size_t count = 0;
    StageText current = {.text = line};
    size_t group_depth = 0;
    int status = 0;
    for (char *p = line; ; p++) {
        if (*p == '\'' || *p == '"') {
            p = strchr(p + 1, *p);
            if (p == NULL) {
                fputs("s3: unmatched quote\n", stderr);
                return 2;
            }
            continue;
        }
        if (*p == '(') {
            if (group_depth == 0) {
                if (current.after_group != NULL || p != current.text + strspn(current.text, " \t")) {
                    fputs("s3: expected a separator before '('\n", stderr);
                    return 2;
                }
                current.text = p + 1;
            }
            group_depth++;
            continue;
        }
        if (*p == ')') {
            if (group_depth == 0) {
                fputs("s3: unexpected ')'\n", stderr);
                return 2;
            }
            group_depth--;
            if (group_depth == 0) {
                // Leave inner parentheses intact for the child shell's own parser.
                *p = '\0';
                current.after_group = p + 1;
            }
            continue;
        }
        char separator = *p;
        if (group_depth != 0) {
            if (separator == '\0') {
                fputs("s3: missing ')'\n", stderr);
                return 2;
            }
            continue;  // The child shell will split its own batch and pipelines.
        }
        if (separator != '|' && separator != ';' && separator != '&' && separator != '\0') {
            continue;
        }
        if (separator == '&' && p[1] == '&') {
            fputs("s3: logical && is unsupported\n", stderr);
            return 2;
        }
        *p = '\0';
        stages[count++] = current;
        if (separator != '|') {
            // Empty semicolon items do not overwrite the last command's status.
            bool empty = count == 1 && current.after_group == NULL &&
                         current.text[strspn(current.text, " \t")] == '\0';
            if (empty && separator == '&') {
                fputs("s3: expected a command before '&'\n", stderr);
                return 2;
            }
            if (!empty) {
                const char *label = NULL;
                if (previous_fd != NULL) {
                    original[p - line] = '\0';
                    label = &original[item_start - line];
                }
                status = run_item(stages, count, previous_fd, separator == '&', label);
                if (previous_fd == NULL && status != 0) {
                    return status;
                }
            }
            count = 0;
            item_start = p + 1;
        }
        if (separator == '\0') {
            return status;
        }
        current = (StageText){.text = p + 1};
    }
}

int main(int argc, char *argv[])
{
    setlocale(LC_COLLATE, "");
    setlocale(LC_CTYPE, "");
    char line[MAX_LINE];
    StageText stages[MAX_LINE];  // Each stage boundary consumes a character in the line.
    int previous_fd;
    char *command = NULL;
    bool nested = argc == 4 && strcmp(argv[1], "--subshell") == 0;
    if (nested) {
        if (!restore_history(argv[2], &previous_fd)) {
            return 2;
        }
        command = argv[3];
    } else {
        if (argc == 3 && strcmp(argv[1], "-c") == 0) {
            command = argv[2];
        } else if (argc != 1) {
            fputs("usage: s3 [-c command]\n", stderr);
            return 2;
        }
        previous_fd = open_current_directory();
    }
    if (!init_shell_executable()) {
        return 1;
    }
    if (jobs_init(argc == 1, nested) < 0) {
        return 1;
    }
    if (command != NULL) {
        if (strlen(command) >= sizeof line) {
            fputs("s3: command exceeds input limit\n", stderr);
            return 2;
        }
        // argv is writable. Reading the command here leaves stdin for its first stage.
        return run_batch(command, &previous_fd, stages);
    }
    while (1) {
        if (read_command_line(line)) {
            run_batch(line, &previous_fd, stages);
        }
    }
}

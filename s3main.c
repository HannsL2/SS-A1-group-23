#include "s3.h"
#include "jobs.h"
#include <locale.h>

// Do we need the launch gate? Yes if the pipeline gets its own process group,
// or if a subshell stage (not the last) could fork before setup is done
bool needs_launch_gate(Stage stages[], int count, bool grouped)
{
    if (grouped) {
        return true;
    }
    for (int i = 0; i + 1 < count; i++) {
        if (stages[i].kind == SUBSHELL) {
            return true;
        }
    }
    return false;
}

// Blocks until every writer has closed the pipe (read gives EOF).
// Tries again if a signal interrupts the read
bool wait_for_close(int reader)
{
    char byte;
    int result;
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
    int release[2];  // parent closes this once every stage is set up, then the kids can go
    int ready[2];    // kids close this once their signals are back to normal
} LaunchGate;

// Runs in each child right after fork: join the job's group,
// reset the signals, then wait at the gate
void join_job(pid_t pgid, LaunchGate *gate)
{
    if (pgid >= 0 && setpgid(0, pgid) < 0) {  // join the job's group (0 = make my own)
        perror("s3: child setpgid");
        _exit(1);
    }
    jobs_child_signals();
    if (gate->ready[0] >= 0) {
        close(gate->ready[0]);
        close(gate->ready[1]);  // tell the parent we're ready for Ctrl-C / Ctrl-Z
    }
    if (gate->release[0] >= 0) {
        close(gate->release[1]);
        if (!wait_for_close(gate->release[0])) {
            _exit(1);
        }
    }
}

// Child side of one stage: hook stdin/stdout up to the pipes, then run it
void child(Stage *stage, int previous_fd, int input,
           int next[2], bool null_input)
{
    if (next[0] >= 0) {
        // don't need the read end of our own output pipe
        // (close it first, it could be sitting on fd 0 if stdin was closed)
        close(next[0]);
    }
    if (null_input) {
        input = open("/dev/null", O_RDONLY);  // background job, don't let it read our input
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
    child_with_redirection(stage, previous_fd);  // never comes back
}

// Forks one child per stage and chains them with pipes,
// then hands the job to jobs.c to wait on (or leave in the background)
int launch_program(Stage stages[], int count, int previous_fd,
                   bool background, char *command)
{
    reap();  // clean up finished jobs first
    bool grouped = jobs_group_pipeline(background);  // does it get its own process group?
    bool null_input = background && !jobs_interactive();  // bg job in a script reads /dev/null
    LaunchGate gate;
    gate.release[0] = -1;  // -1 = pipe not made (yet)
    gate.release[1] = -1;
    gate.ready[0] = -1;
    gate.ready[1] = -1;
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
    Job *job = jobs_new(command, count);  // entry for the jobs list
    int input = -1;
    pid_t pgid = 0;
    bool complete = job != NULL;
    for (int i = 0; complete && i < count; i++) {
        int next[2] = {-1, -1};
        if (i + 1 < count && pipe(next) < 0) {  // pipe to the next stage (none after the last)
            perror("pipe");
            complete = false;
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {  // child
            if (grouped) {
                join_job(pgid, &gate);
            } else {
                join_job(-1, &gate);  // -1 = stay in the current group
            }
            child(&stages[i], previous_fd, input, next, null_input && i == 0);
        }
        if (pid < 0) {
            perror("fork");
            complete = false;
        } else {
            jobs_add_child(job, pid, stages[i].kind == SUBSHELL);
            if (grouped) {
                if (pgid == 0) {
                    pgid = pid;  // first child leads the group
                }
                // set the group from the parent side too, since we don't know who runs
                // first after fork. The gate stops the child exec'ing too early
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
            close(next[1]);  // parent can't keep a write end, or the next stage never gets EOF
        }
        input = next[0];  // this pipe feeds the next stage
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
            // wait for every kid to say ready before giving them the terminal,
            // otherwise an early Ctrl-C / Ctrl-Z could get ignored
            complete = wait_for_close(gate.ready[0]);
        } else {
            close(gate.ready[0]);
        }
    }
    // something failed: kill whatever we already started
    if (!complete) {
        if (job != NULL) {
            jobs_abort(job, pgid);
        }
        if (gate.release[1] >= 0) {
            close(gate.release[1]);
        }
        return 1;
    }
    // wait for it, or leave it in the background
    return jobs_start(job, pgid, background, &gate.release[1]);
}

// previous_fd == NULL means only check the syntax, don't run anything
int run_batch(char *line, int *previous_fd, StageText scratch[]);

// Runs one batch item (one pipeline): parse, check, expand, then run it
int run_item(StageText stage_text[], int count, int *previous_fd,
             bool background, char *command)
{
    Stage *stages = calloc(count, sizeof(Stage));
    if (stages == NULL) {
        perror("calloc");
        return 1;
    }
    int status = 0;
    for (int i = 0; i < count; i++) {
        if (!parse_command(stage_text[i], &stages[i], count == 1)) {
            status = 2;
            break;
        }
    }
    // syntax-check every ( ) body before any file gets opened, so a typo
    // inside the brackets can't empty a file (reusing stage_text is fine now)
    for (int i = 0; status == 0 && i < count; i++) {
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
    // expand * and ? in every stage before anything starts
    for (int i = 0; previous_fd != NULL && status == 0 && i < count; i++) {
        if (!expand_stage_arguments(&stages[i])) {
            status = 1;
        }
    }
    if (status == 0 && previous_fd != NULL) {
        if (!background && count == 1 && stages[0].kind != EXTERNAL_COMMAND &&
            stages[0].kind != SUBSHELL) {
            // cd / exit / jobs on their own run in the shell itself
            status = run_parent_builtin(&stages[0], previous_fd);
        } else {
            status = launch_program(stages, count, *previous_fd, background, command);
        }
    }
    for (int i = 0; i < count; i++) {
        free_stage_matches(&stages[i]);
    }
    free(stages);
    return status;
}

// Splits a line into items (; and &) and stages (|), and runs each item.
// Anything inside ( ) is skipped and left for the child shell
int run_batch(char *line, int *previous_fd, StageText stages[])
{
    // parsing chops the line up with '\0's, so keep a copy for the jobs list
    char original[MAX_LINE];
    if (previous_fd != NULL) {
        strcpy(original, line);
    }
    char *item_start = line;
    int count = 0;
    StageText current;
    current.text = line;
    current.after_group = NULL;
    int group_depth = 0;
    int status = 0;
    for (char *p = line; ; p++) {
        if (*p == '\'' || *p == '"') {
            p = strchr(p + 1, *p);  // jump to the closing quote
            if (p == NULL) {
                fputs("s3: unmatched quote\n", stderr);
                return 2;
            }
            continue;
        }
        if (*p == '(') {
            if (group_depth == 0) {
                // a "(" is only allowed at the start of a stage (after any spaces)
                char *stage_start = current.text + strspn(current.text, " \t");
                if (current.after_group != NULL || p != stage_start) {
                    fputs("s3: expected a separator before '('\n", stderr);
                    return 2;
                }
                current.text = p + 1;  // group body starts after the '('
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
                // our closing ')'. Inner brackets stay for the child to parse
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
            continue;  // inside ( ), the child shell splits this part itself
        }
        if (separator != '|' && separator != ';' && separator != '&' && separator != '\0') {
            continue;
        }
        if (separator == '&' && p[1] == '&') {
            fputs("s3: logical && is unsupported\n", stderr);
            return 2;
        }
        *p = '\0';
        stages[count] = current;  // end of a stage
        count++;
        if (separator != '|') {
            // an empty item (like ;;) is skipped and keeps the last status
            bool empty = count == 1 && current.after_group == NULL &&
                         current.text[strspn(current.text, " \t")] == '\0';
            if (empty && separator == '&') {
                fputs("s3: expected a command before '&'\n", stderr);
                return 2;
            }
            if (!empty) {
                char *label = NULL;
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
        current.text = p + 1;  // start the next stage
        current.after_group = NULL;
    }
}

int main(int argc, char *argv[])
{
    setlocale(LC_COLLATE, "");  // so glob sorts names like the system does
    setlocale(LC_CTYPE, "");
    char line[MAX_LINE];
    StageText stages[MAX_LINE];  // can't have more stages than characters
    int previous_fd;
    char *command = NULL;
    // started by a parent s3 for a ( ) group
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
        previous_fd = open_current_directory();  // cd - history starts at the current dir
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
        // s3 -c: run the one command and quit (stdin stays free for the program)
        return run_batch(command, &previous_fd, stages);
    }
    // normal interactive loop
    while (1) {
        if (read_command_line(line)) {
            run_batch(line, &previous_fd, stages);
        }
    }
}

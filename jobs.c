#define _POSIX_C_SOURCE 200809L
#include "jobs.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

typedef enum { RUNNING, STOPPED, DONE } State;

// One child process in a job
typedef struct {
    pid_t pid;
    State state;
    int status;
    bool subshell;
} Member;

// A job = one pipeline, kept in a linked list
struct Job {
    struct Job *next;
    char *command;
    unsigned long id;             // the [N] number (fg jobs only get one if they stop)
    pid_t pgid;                   // process group, 0 = same group as us
    bool has_modes;  // saved terminal settings for the next fg?
    struct termios modes;
    int count;
    Member members[];  // one per pipeline stage
};

static Job *active;  // list of current jobs
static unsigned long next_id = 1;
static int tty = -1;  // our terminal fd, -1 if not interactive
static pid_t shell_group;
static pid_t previous_terminal_group = -1;
static bool nested_shell;
static bool owns_children = true;
static volatile sig_atomic_t hangup;  // set when a nested shell gets SIGHUP
static sigset_t wake_mask;

// Sets what happens on a signal (a handler, SIG_IGN or SIG_DFL)
int disposition(int sig, void (*action)(int))
{
    struct sigaction sa = {0};
    sa.sa_handler = action;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

// Same, for all the keyboard/terminal signals (Ctrl-C, Ctrl-Z, ...)
int set_terminal_signals(void (*action)(int))
{
    int signals[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU};
    for (int i = 0; i < 5; i++) {  // 5 signals in the list above
        if (disposition(signals[i], action) < 0) {
            perror("s3: sigaction");
            return -1;
        }
    }
    return 0;
}

void wake_on_child(int sig)
{
    (void)sig;  // does nothing, just wakes us up. waitpid does the real work
}

void remember_hangup(int sig)
{
    (void)sig;
    hangup = 1;
}

// Running if anything's running, stopped if anything's stopped, else done
State job_state(Job *job)
{
    State state = DONE;
    for (int i = 0; i < job->count; i++) {
        if (job->members[i].state == RUNNING) {
            return RUNNING;
        }
        if (job->members[i].state == STOPPED) {
            state = STOPPED;
        }
    }
    return state;
}

// Updates the member with this pid after waitpid says it changed
void record_status(pid_t pid, int status)
{
    for (Job *job = active; job != NULL; job = job->next) {
        for (int i = 0; i < job->count; i++) {
            Member *m = &job->members[i];
            if (m->pid == pid && m->state != DONE) {
                m->status = status;
                if (WIFSTOPPED(status)) {
                    m->state = STOPPED;
                } else if (WIFCONTINUED(status)) {
                    m->state = RUNNING;
                } else {
                    m->state = DONE;
                }
                return;
            }
        }
    }
}

void free_job(Job *job)
{
    free(job->command);
    free(job);
}

// Grabs every waiting child status change, without blocking
void collect_changes(void)
{
    int status;
    pid_t pid;
    do {
        pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED);
        if (pid > 0) {
            record_status(pid, status);
        }
    } while (pid > 0 || (pid < 0 && errno == EINTR));
}

// Removes finished jobs from the list
void reap(void)
{
    collect_changes();
    Job *prev = NULL;
    Job *job = active;
    while (job != NULL) {
        Job *next = job->next;
        if (job_state(job) == DONE) {
            // unlink it from the list, then free it
            if (prev == NULL) {
                active = next;
            } else {
                prev->next = next;
            }
            free_job(job);
        } else {
            prev = job;
        }
        job = next;
    }
}

// Sends a signal to every process in a job
void signal_job(Job *job, int sig)
{
    if (job->pgid > 0) {
        kill(-job->pgid, sig);  // negative pid = whole group
    } else {
        // no group of its own (nested shell), so signal our kids one by one
        for (int i = 0; i < job->count; i++) {
            if (job->members[i].state != DONE) {
                kill(job->members[i].pid, sig);
            }
        }
    }
}

// Gives jobs a moment to finish (polls x 10 ms)
void allow_cleanup(int polls)
{
    struct timespec pause;
    pause.tv_sec = 0;
    pause.tv_nsec = 10000000;  // 10 ms
    for (int i = 0; active != NULL && i < polls; i++) {
        nanosleep(&pause, NULL);
        reap();
    }
}

int give_terminal(pid_t group);

// Runs at exit: hang up every job, wait a bit, then kill what's left
void shutdown_jobs(void)
{
    if (!owns_children) {
        return;
    }
    reap();
    for (Job *job = active; job != NULL; job = job->next) {
        signal_job(job, SIGHUP);
        signal_job(job, SIGCONT);
    }
    allow_cleanup(20);  // ~200 ms
    bool nested_cleanup = false;
    for (Job *job = active; job != NULL; job = job->next) {
        if (job->pgid > 0) {
            kill(-job->pgid, SIGKILL);
            continue;
        }
        for (int i = 0; i < job->count; i++) {
            Member *member = &job->members[i];
            if (member->state != DONE) {
                if (member->subshell) {
                    nested_cleanup = true;
                } else {
                    kill(member->pid, SIGKILL);
                }
            }
        }
    }
    // nested shells clean up their own kids, so give them a bit longer
    if (nested_cleanup) {
        allow_cleanup(50);
    }
    while (active != NULL) {
        Job *job = active;
        active = job->next;
        jobs_abort(job, job->pgid);
    }
    if (previous_terminal_group > 0 && tcgetpgrp(tty) == shell_group) {
        give_terminal(previous_terminal_group);  // hand the terminal back to whoever had it
    }
}

// Makes this group the terminal's foreground (the one Ctrl-C goes to)
int give_terminal(pid_t group)
{
    int result;
    do {
        result = tcsetpgrp(tty, group);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        perror("s3: tcsetpgrp");
    }
    return result;
}

// Saves or restores the terminal settings
int terminal_modes(struct termios *modes, bool save)
{
    int result;
    do {
        if (save) {
            result = tcgetattr(tty, modes);
        } else {
            result = tcsetattr(tty, TCSANOW, modes);
        }
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        if (save) {
            perror("s3: tcgetattr");
        } else {
            perror("s3: tcsetattr");
        }
    }
    return result;
}

// Interactive start-up: take control of the terminal
int claim_controlling_terminal(void)
{
    if (!isatty(STDIN_FILENO)) {
        return 0;
    }
    pid_t owner = tcgetpgrp(STDIN_FILENO);
    if (owner < 0) {
        return 0;  // a terminal, but not ours, so just carry on
    }
    while (owner != getpgrp()) {
        // started in the background? stop until we're brought to the front
        sigset_t ttin;
        sigemptyset(&ttin);
        sigaddset(&ttin, SIGTTIN);
        sigdelset(&wake_mask, SIGTTIN);
        if (disposition(SIGTTIN, SIG_DFL) < 0 ||
            sigprocmask(SIG_UNBLOCK, &ttin, NULL) < 0 || raise(SIGTTIN) != 0) {
            perror("s3: wait for terminal");
            return -1;
        }
        owner = tcgetpgrp(STDIN_FILENO);
        if (owner < 0) {
            return 0;
        }
    }
    // our own copy of the terminal fd, so redirecting stdin doesn't lose it
    tty = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    if (tty < 0) {
        perror("s3: duplicate terminal");
        return -1;
    }
    if (set_terminal_signals(SIG_IGN) < 0) {  // the shell itself ignores Ctrl-C / Ctrl-Z
        return -1;
    }
    shell_group = getpid();
    if (getpgrp() != shell_group && setpgid(0, 0) < 0) {
        perror("s3: shell setpgid");
        return -1;
    }
    int result = give_terminal(shell_group);
    if (result == 0 && owner != shell_group) {
        previous_terminal_group = owner;
    }
    return result;
}

// Sets up signals and the terminal when the shell starts
int jobs_init(int allow_terminal, int nested)
{
    nested_shell = nested;
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    // nested shell: catch SIGHUP and handle it in the wait loop,
    // so the hangup gets passed on to its own kids
    if (nested) {
        sigaddset(&blocked, SIGHUP);
        if (disposition(SIGHUP, remember_hangup) < 0) {
            perror("s3: SIGHUP");
            return -1;
        }
    }
    if (disposition(SIGCHLD, wake_on_child) < 0 ||
        sigprocmask(SIG_BLOCK, &blocked, &wake_mask) < 0) {
        perror("s3: SIGCHLD");
        return -1;
    }
    sigdelset(&wake_mask, SIGCHLD);
    if (nested) {
        sigdelset(&wake_mask, SIGHUP);
    }
    // clean up the jobs when we exit
    if (atexit(shutdown_jobs) != 0) {
        fputs("s3: cannot register job cleanup\n", stderr);
        return -1;
    }
    if (allow_terminal && !nested) {
        return claim_controlling_terminal();
    }
    return 0;
}

// True if we own a terminal
int jobs_interactive(void)
{
    return tty >= 0;
}

// Does a new pipeline get its own process group?
int jobs_group_pipeline(int background)
{
    return !nested_shell && (tty >= 0 || background);
}

// In a child after fork: put the signals back to normal
void jobs_child_signals(void)
{
    if (tty >= 0) {
        // only needed if we changed them in the first place
        if (set_terminal_signals(SIG_DFL) < 0) {
            _exit(1);
        }
        close(tty);
        tty = -1;
    }
    // the child can still list jobs, but must never touch the parent's ones
    owns_children = false;
    if (nested_shell) {
        disposition(SIGHUP, SIG_DFL);
    }
    if (disposition(SIGPIPE, SIG_DFL) < 0 || disposition(SIGCHLD, SIG_DFL) < 0) {
        perror("s3: sigaction");
        _exit(1);
    }
    sigprocmask(SIG_SETMASK, &wake_mask, NULL);
}

// Waits for the user to type, reaping finished jobs meanwhile
int jobs_wait_for_input(void)
{
    while (1) {
        if (active == NULL) {
            return 0;
        }
        reap();
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(STDIN_FILENO, &readable);
        // pselect unblocks SIGCHLD only while it waits, so we can't miss one
        int result = pselect(STDIN_FILENO + 1, &readable, NULL, NULL, NULL, &wake_mask);
        if (result >= 0) {
            return 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
}

// New job entry, with the command text trimmed for the jobs list
Job *jobs_new(char *command, int capacity)
{
    Job *job = calloc(1, sizeof(Job) + capacity * sizeof(Member));
    if (job == NULL) {
        perror("s3: calloc job");
        return NULL;
    }
    command += strspn(command, " \t");
    int length = strlen(command);
    while (length > 0 && (command[length - 1] == ' ' || command[length - 1] == '\t')) {
        length--;
    }
    job->command = strndup(command, length);
    if (job->command == NULL) {
        perror("s3: copy job command");
        free(job);
        return NULL;
    }
    return job;
}

// Adds one forked child to the job
void jobs_add_child(Job *job, pid_t pid, int subshell)
{
    Member *m = &job->members[job->count];
    m->pid = pid;
    m->state = RUNNING;
    m->status = 0;
    m->subshell = subshell;
    job->count++;
}

// Something went wrong: kill the job's children and free it
void jobs_abort(Job *job, pid_t pgid)
{
    if (pgid > 0) {
        kill(-pgid, SIGKILL);
    }
    for (int i = 0; i < job->count; i++) {
        if (job->members[i].state != DONE) {
            // kill each one too, in case setpgid failed and it isn't in the group
            kill(job->members[i].pid, SIGKILL);
            while (waitpid(job->members[i].pid, NULL, 0) < 0 && errno == EINTR) {
            }
        }
    }
    free_job(job);
}

// Prints one line, e.g. [1] Stopped sleep 60 | cat
void list_job(FILE *out, Job *job)
{
    char *state = "Running";
    if (job_state(job) == STOPPED) {
        state = "Stopped";
    }
    fprintf(out, "[%lu] %s %s\n", job->id, state, job->command);
}

// Sends SIGCONT to the whole job
int resume_job(Job *job)
{
    if (kill(-job->pgid, SIGCONT) < 0) {
        perror("s3: SIGCONT");
        return -1;
    }
    for (int i = 0; i < job->count; i++) {
        if (job->members[i].state == STOPPED) {
            job->members[i].state = RUNNING;
        }
    }
    return 0;
}

// Is any part of the job stopped?
bool has_stopped_members(Job *job)
{
    for (int i = 0; i < job->count; i++) {
        if (job->members[i].state == STOPPED) {
            return true;
        }
    }
    return false;
}

// Waits for a foreground job to finish or stop, returns its status
int wait_foreground(Job *job)
{
    while (1) {
        collect_changes();
        if (hangup) {
            exit(128 + SIGHUP);  // atexit passes the hangup on to our kids
        }
        State state = job_state(job);
        if (state == DONE) {
            int last = job->members[job->count - 1].status;
            // status of the last stage
            if (WIFEXITED(last)) {
                return WEXITSTATUS(last);
            }
            return 128 + WTERMSIG(last);  // killed by a signal
        }
        if (tty >= 0 && state == STOPPED) {
            int i = 0;
            while (job->members[i].state == DONE) {
                i++;
            }
            return 128 + WSTOPSIG(job->members[i].status);
        }
        // sleep until a child changes. One that came in just now is
        // still pending, so sigsuspend wakes straight away
        sigsuspend(&wake_mask);
    }
}

// Runs a job in the foreground: give it the terminal, wait, take it back
int foreground(Job *job, int *gate_write)
{
    struct termios shell_modes;
    int status = 1;
    bool has_shell_modes = false;
    bool has_terminal = false;
    bool keep_terminal_changes = false;
    bool ok = true;  // goes false if any step below fails

    // give the job the terminal
    if (tty >= 0) {
        has_shell_modes = terminal_modes(&shell_modes, true) == 0;
        if (!has_shell_modes || give_terminal(job->pgid) < 0) {
            ok = false;
        } else {
            has_terminal = true;
            if (job->has_modes && terminal_modes(&job->modes, false) < 0) {
                ok = false;
            }
        }
    }

    // get the job going
    if (ok) {
        if (gate_write == NULL) {
            // fg: wake it up once. If it stops again after that, report it
            collect_changes();
            if (has_stopped_members(job) && resume_job(job) < 0 && errno != ESRCH) {
                ok = false;
            }
        } else if (*gate_write >= 0) {  // new job: open the gate so the kids can start
            close(*gate_write);
            *gate_write = -1;
        }
    }

    // wait for it
    if (ok) {
        status = wait_foreground(job);  // blocks till it's done or stopped
        // keep tty changes from a command that finished normally (e.g. stty -echo),
        // unless fg had put saved job settings in
        keep_terminal_changes = has_terminal && !job->has_modes && job_state(job) == DONE &&
                                WIFEXITED(job->members[job->count - 1].status);
    }

    // take the terminal back
    if (has_terminal) {
        give_terminal(shell_group);
        if (job_state(job) == STOPPED) {
            // save its settings for the next fg
            job->has_modes = terminal_modes(&job->modes, true) == 0;
        }
    }
    if (has_shell_modes && !keep_terminal_changes) {
        terminal_modes(&shell_modes, false);
    }
    if (gate_write != NULL && *gate_write >= 0) {
        // handoff failed: kill the kids still waiting at the gate
        signal_job(job, SIGKILL);
        close(*gate_write);
        *gate_write = -1;
        wait_foreground(job);
    }
    if (job_state(job) == STOPPED && tty >= 0) {
        if (!job->id) {
            job->id = next_id++;
        }
        list_job(stderr, job);
    }
    reap();
    return status;
}

// Adds a launched job to the list, then waits for it or leaves it running
int jobs_start(Job *job, pid_t pgid, int background, int *gate_write)
{
    job->pgid = pgid;
    job->next = active;
    active = job;
    if (!background) {
        return foreground(job, gate_write);
    }
    job->id = next_id++;
    if (tty >= 0) {
        fprintf(stderr, "[%lu] %ld\n", job->id, (long)pgid);  // e.g. [1] 12345
    }
    if (*gate_write >= 0) {
        close(*gate_write);
        *gate_write = -1;
    }
    return 0;
}

// Picks the job for fg/bg: %N, or the newest one if there's no number
Job *select_job(int argc, char **argv, bool background)
{
    unsigned long id = 0;
    if (argc > 1) {
        char *end;
        errno = 0;
        bool has_id = argc == 2 && argv[1][0] == '%' && argv[1][1] >= '1' && argv[1][1] <= '9';
        if (has_id) {
            id = strtoul(argv[1] + 1, &end, 10);
            has_id = errno == 0 && *end == '\0';
        }
        if (!has_id) {
            fprintf(stderr, "s3: usage: %s [%%id]\n", argv[0]);
            return NULL;
        }
    }
    Job *selected = NULL;
    for (Job *job = active; job != NULL; job = job->next) {
        if (id != 0 && id == job->id) {
            return job;
        }
        if (id == 0 && (!background || job_state(job) == STOPPED) &&
            (selected == NULL || job->id > selected->id)) {
            selected = job;
        }
    }
    if (selected == NULL) {
        if (id != 0) {
            fprintf(stderr, "s3: %s: no such job\n", argv[0]);
        } else {
            fprintf(stderr, "s3: %s: no current job\n", argv[0]);
        }
    }
    return selected;
}

// jobs, fg and bg
int jobs_builtin(int argc, char **argv)
{
    if (owns_children) {
        reap();
    }
    if (strcmp(argv[0], "jobs") == 0) {
        if (argc != 1) {
            fputs("s3: usage: jobs\n", stderr);
            return 1;
        }
        for (Job *job = active; job != NULL; job = job->next) {
            list_job(stdout, job);
        }
        if (fflush(stdout) != 0) {
            return 1;
        }
        return 0;
    }
    if (tty < 0) {
        fprintf(stderr, "s3: %s requires a controlling terminal\n", argv[0]);
        return 1;
    }
    bool background = strcmp(argv[0], "bg") == 0;
    Job *job = select_job(argc, argv, background);
    if (job == NULL) {
        return 1;
    }
    if (!background) {
        return foreground(job, NULL);
    }
    if (!has_stopped_members(job)) {
        return 0;  // nothing to resume
    }
    if (resume_job(job) == 0) {
        return 0;
    }
    return 1;
}

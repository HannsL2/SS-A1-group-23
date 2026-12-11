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

typedef struct {
    pid_t pid;
    State state;
    int status;
    bool subshell;
} Member;

struct Job {
    struct Job *next;
    char *command;
    unsigned long id;             // A foreground job gets an ID only if it stops.
    pid_t pgid;                   // Zero means children share the enclosing group.
    bool has_modes;
    struct termios modes;
    size_t count;
    Member members[];
};

static Job *active;
static unsigned long next_id = 1;
static int tty = -1;
static pid_t shell_group;
static pid_t previous_terminal_group = -1;
static bool nested_shell;
static bool owns_children = true;
static volatile sig_atomic_t hangup;
static sigset_t wake_mask;

static int disposition(int sig, void (*action)(int))
{
    struct sigaction sa = {0};
    sa.sa_handler = action;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

static int set_terminal_signals(void (*action)(int))
{
    const int signals[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU};
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; ++i) {
        if (disposition(signals[i], action) < 0) {
            perror("s3: sigaction");
            return -1;
        }
    }
    return 0;
}

static void wake_on_child(int sig)
{
    (void)sig;  // waitpid in the shell loop is the sole consumer of status changes.
}

static void remember_hangup(int sig)
{
    (void)sig;
    hangup = 1;
}

static State job_state(const Job *job)
{
    State state = DONE;
    for (size_t i = 0; i < job->count; ++i) {
        if (job->members[i].state == RUNNING) {
            return RUNNING;
        }
        if (job->members[i].state == STOPPED) {
            state = STOPPED;
        }
    }
    return state;
}

static void record_status(pid_t pid, int status)
{
    for (Job *job = active; job; job = job->next) {
        for (size_t i = 0; i < job->count; ++i) {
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

static void free_job(Job *job)
{
    free(job->command);
    free(job);
}

static void collect_changes(void)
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

void jobs_reap(void)
{
    collect_changes();
    Job **link = &active;
    while (*link) {
        Job *job = *link;
        if (job_state(job) == DONE) {
            *link = job->next;
            free_job(job);
        } else {
            link = &job->next;
        }
    }
}

static void signal_job(const Job *job, int sig)
{
    if (job->pgid > 0) {
        kill(-job->pgid, sig);
    } else {
        // A nested shell shares its parent's group and may signal only its own children.
        for (size_t i = 0; i < job->count; ++i) {
            if (job->members[i].state != DONE) {
                kill(job->members[i].pid, sig);
            }
        }
    }
}

static void allow_cleanup(int polls)
{
    const struct timespec pause = {.tv_nsec = 10000000};
    for (int i = 0; active && i < polls; ++i) {
        nanosleep(&pause, NULL);
        jobs_reap();
    }
}

static int give_terminal(pid_t group);

static void shutdown_jobs(void)
{
    if (!owns_children) {
        return;
    }
    jobs_reap();
    for (Job *job = active; job; job = job->next) {
        signal_job(job, SIGHUP);
        signal_job(job, SIGCONT);
    }
    allow_cleanup(20);
    bool nested_cleanup = false;
    for (Job *job = active; job; job = job->next) {
        if (job->pgid > 0) {
            kill(-job->pgid, SIGKILL);
            continue;
        }
        for (size_t i = 0; i < job->count; ++i) {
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
    // In a shared group a nested s3 is responsible for killing and reaping its
    // own HUP-resistant workers. Give all such shells one shared cleanup window.
    if (nested_cleanup) {
        allow_cleanup(50);
    }
    while (active) {
        Job *job = active;
        active = job->next;
        jobs_abort(job, job->pgid);
    }
    if (previous_terminal_group > 0 && tcgetpgrp(tty) == shell_group) {
        give_terminal(previous_terminal_group);
    }
}

static int give_terminal(pid_t group)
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

static int terminal_modes(struct termios *modes, bool save)
{
    int result;
    do {
        result = save ? tcgetattr(tty, modes) : tcsetattr(tty, TCSANOW, modes);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        perror(save ? "s3: tcgetattr" : "s3: tcsetattr");
    }
    return result;
}

static int claim_controlling_terminal(void)
{
    if (!isatty(STDIN_FILENO)) {
        return 0;
    }
    pid_t owner = tcgetpgrp(STDIN_FILENO);
    if (owner < 0) {
        return 0;  // A tty descriptor can belong to another session.
    }
    while (owner != getpgrp()) {
        // An interactive s3 launched as a background job may claim the tty only
        // once its invoking shell foregrounds it.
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
    // A dedicated descriptor still names the controlling tty during builtin redirections.
    tty = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    if (tty < 0) {
        perror("s3: duplicate terminal");
        return -1;
    }
    if (set_terminal_signals(SIG_IGN) < 0) {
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

int jobs_init(int allow_terminal, int nested)
{
    nested_shell = nested;
    sigset_t child;
    sigemptyset(&child);
    sigaddset(&child, SIGCHLD);
    // A nested shell receiving HUP must pass it down its own tree. Block it during
    // launch and deliver it in the wait loop, where cleanup can safely walk the table.
    if (nested) {
        sigaddset(&child, SIGHUP);
        if (disposition(SIGHUP, remember_hangup) < 0) {
            perror("s3: SIGHUP");
            return -1;
        }
    }
    if (disposition(SIGCHLD, wake_on_child) < 0 ||
        sigprocmask(SIG_BLOCK, &child, &wake_mask) < 0) {
        perror("s3: SIGCHLD");
        return -1;
    }
    sigdelset(&wake_mask, SIGCHLD);
    if (nested) {
        sigdelset(&wake_mask, SIGHUP);
    }
    if (atexit(shutdown_jobs) != 0) {
        fputs("s3: cannot register job cleanup\n", stderr);
        return -1;
    }
    return allow_terminal && !nested ? claim_controlling_terminal() : 0;
}

int jobs_interactive(void)
{
    return tty >= 0;
}

int jobs_group_pipeline(int background)
{
    return !nested_shell && (tty >= 0 || background);
}

void jobs_child_signals(void)
{
    if (tty >= 0) {
        // Only the interactive shell overrode its caller's terminal signals.
        if (set_terminal_signals(SIG_DFL) < 0) {
            _exit(1);
        }
        close(tty);
        tty = -1;
    }
    // A pipeline's jobs builtin can list this snapshot, but it owns no wait
    // statuses and must never signal, foreground, or clean up its parent's jobs.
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

int jobs_wait_for_input(void)
{
    for (;;) {
        if (active == NULL) {
            return 0;
        }
        jobs_reap();
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(STDIN_FILENO, &readable);
        // SIGCHLD stays blocked between reaping and this atomic unblock-and-wait.
        int result = pselect(STDIN_FILENO + 1, &readable, NULL, NULL, NULL, &wake_mask);
        if (result >= 0) {
            return 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
}

Job *jobs_new(const char *command, size_t capacity)
{
    Job *job = calloc(1, sizeof *job + capacity * sizeof(Member));
    if (!job) {
        perror("s3: calloc job");
        return NULL;
    }
    command += strspn(command, " \t");
    size_t length = strlen(command);
    while (length > 0 && (command[length - 1] == ' ' || command[length - 1] == '\t')) {
        --length;
    }
    job->command = strndup(command, length);
    if (!job->command) {
        perror("s3: copy job command");
        free(job);
        return NULL;
    }
    return job;
}

void jobs_add_child(Job *job, pid_t pid, int subshell)
{
    job->members[job->count++] = (Member){.pid = pid, .state = RUNNING, .subshell = subshell};
}

void jobs_abort(Job *job, pid_t pgid)
{
    if (pgid > 0) {
        kill(-pgid, SIGKILL);
    }
    for (size_t i = 0; i < job->count; ++i) {
        if (job->members[i].state != DONE) {
            // A failed setpgid can leave a newly forked child outside the intended group.
            kill(job->members[i].pid, SIGKILL);
            while (waitpid(job->members[i].pid, NULL, 0) < 0 && errno == EINTR) {
            }
        }
    }
    free_job(job);
}

static void list_job(FILE *out, const Job *job)
{
    fprintf(out, "[%lu] %s %s\n", job->id,
            job_state(job) == STOPPED ? "Stopped" : "Running", job->command);
}

static int resume_job(Job *job)
{
    if (kill(-job->pgid, SIGCONT) < 0) {
        perror("s3: SIGCONT");
        return -1;
    }
    for (size_t i = 0; i < job->count; ++i) {
        if (job->members[i].state == STOPPED) {
            job->members[i].state = RUNNING;
        }
    }
    return 0;
}

static bool has_stopped_members(const Job *job)
{
    for (size_t i = 0; i < job->count; ++i) {
        if (job->members[i].state == STOPPED) {
            return true;
        }
    }
    return false;
}

static int wait_foreground(Job *job)
{
    for (;;) {
        collect_changes();
        if (hangup) {
            exit(128 + SIGHUP);  // atexit relays HUP to this nested shell's own children.
        }
        State state = job_state(job);
        if (state == DONE) {
            int last = job->members[job->count - 1].status;
            return WIFEXITED(last) ? WEXITSTATUS(last) : 128 + WTERMSIG(last);
        }
        if (tty >= 0 && state == STOPPED) {
            size_t i = 0;
            while (job->members[i].state == DONE) {
                ++i;
            }
            return 128 + WSTOPSIG(job->members[i].status);
        }
        // SIGCHLD is blocked while inspecting state. A status change in this gap
        // remains pending and immediately wakes sigsuspend.
        sigsuspend(&wake_mask);
    }
}

static int foreground(Job *job, int *gate_write)
{
    struct termios shell_modes;
    int status = 1;
    bool has_shell_modes = false;
    bool has_terminal = false;
    bool keep_terminal_changes = false;
    if (tty >= 0) {
        has_shell_modes = terminal_modes(&shell_modes, true) == 0;
        if (!has_shell_modes || give_terminal(job->pgid) < 0) {
            goto reclaim;
        }
        has_terminal = true;
        if (job->has_modes && terminal_modes(&job->modes, false) < 0) {
            goto reclaim;
        }
    }
    if (gate_write == NULL) {
        // Resume once after the handoff. A subsequent stop belongs to the job
        // and must be reported, even when its signal is SIGTTIN or SIGTTOU.
        collect_changes();
        if (has_stopped_members(job) && resume_job(job) < 0 && errno != ESRCH) {
            goto reclaim;
        }
    } else if (*gate_write >= 0) {
        close(*gate_write);
        *gate_write = -1;
    }
    status = wait_foreground(job);
    // A normally completed command can deliberately change tty settings. If fg
    // installed saved job modes, restore the shell's own settings on return.
    keep_terminal_changes = has_terminal && !job->has_modes && job_state(job) == DONE &&
                            WIFEXITED(job->members[job->count - 1].status);

reclaim:
    if (has_terminal) {
        give_terminal(shell_group);
        if (job_state(job) == STOPPED) {
            job->has_modes = terminal_modes(&job->modes, true) == 0;
        }
    }
    if (has_shell_modes && !keep_terminal_changes) {
        terminal_modes(&shell_modes, false);
    }
    if (gate_write != NULL && *gate_write >= 0) {
        // Failed handoff: terminate gated children before exposing them to the terminal.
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
    jobs_reap();
    return status;
}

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
        fprintf(stderr, "[%lu] %ld\n", job->id, (long)pgid);
    }
    if (*gate_write >= 0) {
        close(*gate_write);
        *gate_write = -1;
    }
    return 0;
}

static Job *select_job(int argc, char **argv, bool background)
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
    for (Job *job = active; job; job = job->next) {
        if (id && id == job->id) {
            return job;
        }
        if (!id && (!background || job_state(job) == STOPPED) &&
            (!selected || job->id > selected->id)) {
            selected = job;
        }
    }
    if (!selected) {
        fprintf(stderr, "s3: %s: %s\n", argv[0], id ? "no such job" : "no current job");
    }
    return selected;
}

int jobs_builtin(int argc, char **argv)
{
    if (owns_children) {
        jobs_reap();
    }
    if (strcmp(argv[0], "jobs") == 0) {
        if (argc != 1) {
            fputs("s3: usage: jobs\n", stderr);
            return 1;
        }
        for (Job *job = active; job; job = job->next) {
            list_job(stdout, job);
        }
        return fflush(stdout) == 0 ? 0 : 1;
    }
    if (tty < 0) {
        fprintf(stderr, "s3: %s requires a controlling terminal\n", argv[0]);
        return 1;
    }
    bool background = strcmp(argv[0], "bg") == 0;
    Job *job = select_job(argc, argv, background);
    if (!job) {
        return 1;
    }
    if (!background) {
        return foreground(job, NULL);
    }
    return !has_stopped_members(job) || resume_job(job) == 0 ? 0 : 1;
}

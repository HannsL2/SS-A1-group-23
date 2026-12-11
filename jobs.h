#ifndef S3_JOBS_H
#define S3_JOBS_H

#include <stddef.h>
#include <sys/types.h>

typedef struct Job Job;

int jobs_init(int allow_terminal, int nested);
int jobs_interactive(void);
int jobs_group_pipeline(int background);
void jobs_child_signals(void);
int jobs_wait_for_input(void);
void jobs_reap(void);

Job *jobs_new(const char *command, size_t capacity);
void jobs_add_child(Job *job, pid_t pid, int subshell);
int jobs_start(Job *job, pid_t pgid, int background, int *gate_write);
void jobs_abort(Job *job, pid_t pgid);
int jobs_builtin(int argc, char **argv);

#endif

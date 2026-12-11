#ifndef _S3_H_
#define _S3_H_

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

///See reference for what these libraries provide
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdbool.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

///Constants for array sizes, defined for clarity and code readability
#define MAX_LINE 1024
#define MAX_ARGS 128

///Enum for readable argument indices (use where required)
enum ArgIndex
{
    ARG_PROGNAME,
    ARG_1,
};

// One pipeline stage as raw text
typedef struct {
    char *text;
    char *after_group;  // NULL for a normal command, else the text after ')'
} StageText;

// One < > or >> redirect
typedef struct {
    const char *path;
    int stream;  // 0 = stdin, 1 = stdout
    int flags;  // flags for open()
} Redirection;

// One parsed stage, ready to run
typedef struct {
    char *args[MAX_ARGS];
    int argsc;
    struct GlobMatches *matches;  // glob results that args point into
    enum { EXTERNAL_COMMAND, BUILTIN_CD, BUILTIN_EXIT, BUILTIN_JOB, SUBSHELL } kind;
    Redirection redirections[2];  // max one for stdin and one for stdout
    int redirection_count;
} Stage;

bool read_command_line(char line[]);
void construct_shell_prompt(void);
int open_current_directory(void);
int run_cd(char *args[], int argsc, int *previous_fd);
bool parse_stage(StageText input, Stage *stage, bool standalone);
bool expand_stage_arguments(Stage *stage);
void free_stage_matches(Stage *stage);
bool connect_stream(int fd, int stream);
int run_parent_builtin(Stage *stage, int *previous_fd);
bool init_shell_executable(void);
bool restore_history(const char *argument, int *previous_fd);
void execute_child(Stage *stage, int previous_fd);  // never returns

#endif

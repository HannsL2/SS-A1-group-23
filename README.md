# s3 Shell (Software Systems Assignment 1)

## Table of Contents

- [1. Introduction](#1-introduction)
- [2. Build and run](#2-build-and-run)
- [3. Features and code overview](#3-features-and-code-overview)
- [4. Subshells](#4-subshells)
- [5. Combined redirection](#5-combined-redirection)
- [6. Filename globbing](#6-filename-globbing)
- [7. Job control](#7-job-control)
- [8. Testing](#8-testing)
- [9. Limitations](#9-limitations)

## 1. Introduction

This is Group 23's shell, `s3`, for Software Systems Assignment 1. It covers all seven core sections of the brief and three Section 8 extensions: combined redirection, filename globbing and job control.

| File | Contents |
|---|---|
| [s3main.c](s3main.c) | Main loop, batch parser and pipeline launcher |
| [s3.c](s3.c) / [s3.h](s3.h) | Commands, redirection, `cd`, subshells and globbing |
| [jobs.c](jobs.c) / [jobs.h](jobs.h) | Job table, process groups and terminal handoff |
| [README.pdf](README.pdf) | Submission PDF |

## 2. Build and run

The lecturer's build, from the repo root on macOS or Linux:

```sh
gcc *.c -o s3
```

The strict C11 build:

```sh
cc -std=c11 -Wall -Wextra -Wpedantic -Werror s3main.c s3.c jobs.c -o s3
```

Run `./s3` for an interactive prompt, or `./s3 -c 'echo hello'` to run one command line.

## 3. Features and code overview

### 3.1 Features

| Section | What it does | Status |
|---|---|---|
| 1 · Basic commands | Runs programs with arguments, and `exit` | Done |
| 2 · Redirection | `<`, `>` and `>>` | Done |
| 3 · Directory changes | `cd`, `cd -`, current directory in the prompt | Done |
| 4 · Pipes | Stages run at the same time, EOF passes through | Done |
| 5 · Batches | `;` items run left to right, waiting for every stage | Done |
| 6 · Subshells | `( )` groups can `cd` or `exit` without affecting the parent | Done |
| 7 · Nested subshells | Each shell carries on after its own `)` | Done |
| 8a · Combined redirection | Input and output on one stage, in either order | Done (stretch) |
| 8b · Filename globbing | `*` and `?`, aware of quotes | Done (stretch) |
| 8c · Job control | Background jobs, `jobs`, `fg` and `bg` | Done (stretch) |

To try the lecturer's original examples, save [phrases.txt](https://raw.githubusercontent.com/sarimbaig01/elec50014/main/txt/phrases.txt) as `txt/phrases.txt`.

### 3.2 Main functions

The names follow the starter code where they fit.

| Function | File | What it does |
|---|---|---|
| `read_command_line` | `s3.c` | Prints the prompt and reads one line, a byte at a time |
| `construct_shell_prompt` | `s3.c` | Prints `[<current dir> s3]$` |
| `run_batch` | `s3main.c` | Splits a line into `;` / `&` items and `\|` stages, skipping over `( )` groups |
| `parse_command` | `s3.c` | Splits one stage into arguments and redirections |
| `launch_program` | `s3main.c` | Forks one child per stage, connects the pipes and hands the job to `jobs.c` |
| `child` | `s3main.c` | Child side of a stage: connects stdin/stdout to the pipes |
| `child_with_redirection` | `s3.c` | Applies the stage's file redirections, then runs the command, builtin or subshell |
| `run_parent_builtin` / `run_cd` | `s3.c` | Runs `cd`, `exit`, `jobs`, `fg` and `bg` inside the shell itself |
| `expand_stage_arguments` | `s3.c` | Expands `*` and `?` with `glob` |
| `reap` | `jobs.c` | Collects finished children and removes finished jobs |

## 4. Subshells

### 4.1 Overview

A `(` at the start of a stage opens a group. The parser counts unquoted brackets, and when the count gets back to zero it has found this shell's closing `)`. Everything inside, including inner brackets, pipes and `;`, is passed to a child shell to parse.

To see which shell carries on after an inner `exit`:

```sh
./s3 -c '((echo inner; exit; echo unreachable); echo outer); echo parent'
```

This prints `inner`, `outer` and `parent` on separate lines.

### 4.2 Implementation

- The shell forks the stage, connects its streams, and uses `execvp` to start another copy of `s3` with the group body as its argument. The child parses any nested group the same way. [Batch parser and pipeline launcher](s3main.c)
- Each child starts in its parent's directory with its parent's `cd -` history. A `cd` inside the group lasts for the rest of that group, and an `exit` returns to the parent.
- The `cd -` history is kept as an open directory, not a path, so it still works if the folder has been renamed. [Subshell launch and history transfer](s3.c)
- To find its own executable after a `cd`, `s3` saves its path at startup on macOS and uses `/proc/self/exe` on Linux.

### 4.3 Example: a group in a pipeline

For `yes | (cat) | head -n 1; echo after`, the outer shell starts three stages:

1. The middle shell gives its input and output to `cat`.
2. `head` reads one line and exits, so the next write by `cat` gets `SIGPIPE`.
3. The middle shell reaps `cat` and exits, which closes the read end of the first pipe.
4. The next write by `yes` gets `SIGPIPE`.
5. The outer shell reaps all three stages, then runs `echo after`.

### 4.4 Other behaviour

- With `-c`, the command comes from the argument and stdin stays free for the programs. For example, `printf 'final byte' | ./s3 -c 'cat'` prints exactly those ten bytes, with no prompt or newline added.
- A pipeline's exit status comes from its last stage. A batch returns the status of its last item. A background launch returns 0 straight away. An empty item keeps the previous status.

## 5. Combined redirection

### 5.1 Example

The lecturer's example, using the shell and folder set up in [section 6.1](#61-example):

```sh
printf '%s\n' pear Apple apple Apple > "$fixture/unsorted.txt"
printf '%s\n' 'This longer line should disappear completely.' > "$fixture/sorted.txt"
printf '%s\n' Apple Apple apple pear > "$fixture/expected.txt"
(cd "$fixture" && LC_ALL=C "$shell" -c 'sort < unsorted.txt > sorted.txt')
cmp "$fixture/expected.txt" "$fixture/sorted.txt"
```

On success, both `s3` and `cmp` print nothing, and the file holds exactly `Apple\nApple\napple\npear\n`.

### 5.2 Rules

- Each stage takes one input file (`<`) and one output file (`>` overwrites, `>>` appends), in either order.
- Spaces around the operators are optional: `printf x>out; printf y>>out; cat<out` prints `xy`.
- New files use the shell's umask. Existing files keep their permissions.
- Quotes keep operators literal. `echo ">"` prints `>`, and in `sort < "in > file" -r > "out < file"` each quoted name is one file and `sort` gets `-r`.
- Other arguments keep their order wherever the redirections are.

### 5.3 Errors and order

- The whole pipeline, including group bodies, is checked before any file is opened.
- A missing filename, a second redirection for the same stream, or a numbered one like `2>errors` is a syntax error. In `echo 2 >out`, the space makes `2` a normal argument.
- Files open left to right within a stage. If `missing` doesn't exist:
  - `touch ran < missing > saved` leaves `saved` untouched.
  - `touch ran > saved < missing` creates or empties `saved` first.
  - Neither runs `touch`, so `ran` is never created.

### 5.4 With pipes, groups and built-ins

- A file replaces the pipe on that side of the stage.
- A group takes its redirections after the closing `)`.
- For a standalone `cd` or `exit`, the files open before the built-in runs. Relative names on `cd` are resolved in the directory being left, and later commands go back to the shell's normal streams.
- In an interactive shell, Ctrl-C cancels a built-in stuck waiting on a FIFO and restores its streams. Files already created or emptied stay that way.

## 6. Filename globbing

### 6.1 Example

From the repo root, the outer single quotes pass the command unchanged to `s3 -c`, so `s3` does the expanding:

```sh
shell="$PWD/s3"
fixture=$(mktemp -d "${TMPDIR:-/tmp}/s3-glob.XXXXXX")
touch "$fixture/raw*1.txt" "$fixture/raw*2.txt" "$fixture/rawX1.txt" "$fixture/raw*12.txt"
(cd "$fixture" && LC_ALL=C "$shell" -c 'printf "<%s>\n" "raw*"?.txt "*.txt" none-?.zzz')
```

Each output line is one argument:

```text
<raw*1.txt>
<raw*2.txt>
<*.txt>
<none-?.zzz>
```

The quoted `*` in `"raw*"?.txt` only matches a real star in the name. The unquoted `?` matches one character, so `raw*12.txt` is too long to match.

### 6.2 Rules

- An unquoted `*` matches any number of characters and `?` matches exactly one. This works in command names and arguments, including `cd`.
- A wildcard never crosses a `/`. Hidden names only match if the pattern starts with a literal `.`, so `logs/*/run?.txt` skips hidden folders.
- Quotes only protect what's inside them. Brackets and backslashes are normal characters.
- A pattern with no matches is passed on as typed, minus its quotes.
- Matches are sorted (the examples use `LC_ALL=C`) and replace the word in place. Each match stays one argument, even with spaces or punctuation in the name.
- Expansion happens just before the command runs, so an earlier `cd` or new file in the same batch counts.
- Redirection targets are never expanded. `echo mark > *.log` writes to a file literally called `*.log`.

## 7. Job control

### 7.1 Try it

Start `./s3` in a terminal after building:

1. Type `sleep 60 | cat`, then press **Ctrl-Z**. The prompt comes back and `jobs` shows one stopped pipeline. The number in brackets is its job ID.
2. Type `bg %1`, then `echo ready`. `ready` prints while the pipeline keeps running. You can also start a background job directly with `sleep 10 & echo next`.
3. Type `fg %1` and press **Ctrl-C**. The pipeline is interrupted, and `echo alive` runs at the next prompt.

When we tested this, Ctrl-Z stopped both members of the pipeline, `bg` resumed it while the shell ran `echo ready`, and after `fg` and Ctrl-C the shell reaped both children and ran `echo alive`.

### 7.2 Commands

- An unquoted `&` after a command, group or pipeline runs it in the background. It can end the line or sit between two items. A quoted `"&"` is a normal argument, and a `&` inside a globbed filename stays part of the name.
- `jobs` lists active jobs with their IDs and whether they're running or stopped. A pipeline stays listed while any stage is alive. Finished jobs are cleaned up while the shell is idle.
- `fg %N` brings job N to the front, resuming it if stopped. `bg %N` resumes a stopped job in the background. With no number, `fg` picks the newest active job and `bg` picks the newest stopped job.

### 7.3 Process groups and the terminal

- Each pipeline gets one process group, shared by its nested shells, so Ctrl-Z and Ctrl-C reach the whole job. [Job states and terminal handoff](jobs.c)
- When a job stops, its terminal settings are saved for the next `fg`, and the shell's own settings come back at the prompt. A foreground command that finishes normally can leave a change on purpose, as `stty -echo` does.
- A background job that reads the terminal, like `cat &`, stops until you bring it to the front.
- With `s3 -c`, piped input or nested shells, `&` and `jobs` still work with a local job table. The first stage of a background pipeline reads from `/dev/null` unless it has an input redirection. `fg` and `bg` need the top-level interactive shell with a real terminal. A background `cd` or `exit` only affects its own job.
- On `exit` or EOF, the shell sends its jobs `SIGHUP` then `SIGCONT`, so stopped jobs can handle the hangup. It reaps its children and kills any still running after a short grace period.

### 7.4 macOS note

On macOS 15 and 26.1, `/bin/cat &` stops on its terminal read as expected, but after `fg` Apple's `cat` prints `Interrupted system call`. This happens under native `/bin/sh` too. Use `/usr/bin/perl -pe '' &` instead, and press Ctrl-D on an empty line to finish. On Ubuntu, plain `cat` works.

## 8. Testing

We tested every section on macOS 26.1 and Ubuntu 24.04, with both the lecturer's build and the strict C11 build. This covered the lecturer's examples for each section, plus extra cases for redirection order, deep and renamed directories, nested subshells and job control in a real terminal.

Some results from the extension tests:

- **Globbing:** `two words.txt` and `alpha;1.txt` each reached the program as one argument through a pipeline.
- **Combined redirection:** with `saved` holding `KEEP` and `missing` absent, `touch ran < missing > saved` kept the file, the reverse order emptied it, and neither created `ran`.
- **Job control:** Ctrl-Z stopped every stage of a pipeline, `bg` and `fg` resumed it, and Ctrl-C after `fg` interrupted the whole pipeline.

## 9. Limitations

- **Groups:** a group fills one stage, though a line can have several groups side by side. Brackets inside quotes are normal characters. An empty group does nothing, and unmatched brackets give an error. Nesting depth is only limited by line length and OS resources. Batch items that already finished keep their effects.
- **Line length:** up to 1,023 bytes per line, not counting the newline (the same for `s3 -c`). A longer line is skipped with one error, and the next line still works.
- **Arguments:** up to 127 tokens per command, counting redirection operators and filenames. After globbing, up to 127 arguments including the command name. Going over gives an error before any file is opened.
- **Not supported:** brace and variable expansion, backslash escapes, and `&&` / `||`. Extra semicolons at the start, middle or end of a line are fine.

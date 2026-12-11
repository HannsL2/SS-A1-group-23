# s3 — Software Systems Assignment 1

Group 23’s A1 shell implements Tasks 1–7, combined input/output redirection, pathname globbing and job control. The five build files are from tested commit `eacc467`, merged into `main` at `cc08a5f`. They build on study reference `26f76f15`. [Tested source](https://github.com/Kage347/SS-A1-group-23-submission/tree/eacc467c0c0cf0baf5e14ea1f68d26368c9c8c5f) · [Earlier reference](https://github.com/Kage347/SS-A1-group-23/tree/26f76f15cf9e22ac2b7b76342394e7f738c21fc3)

Build with `gcc *.c -o s3`. Run `./s3` for an interactive session or `./s3 -c 'command'` for a single command line. The same five source files passed all 16 documented suites on macOS 26.1 and GitHub-hosted Ubuntu 24.04, including eight job-control scenarios in a controlling terminal. [Ubuntu verification](https://github.com/Kage347/SS-A1-group-23-submission/actions/runs/48779237323) · [A1 feature and contribution summary](README.pdf)

The A1 archive contains the five source files and the top-level PDF. `CID2` reserves the place for the second student’s CID. [A1 baseline ZIP](submission/02730851_CID2.zip)

## What the stretch tests showed

- **Job control.** Ctrl-Z stopped both pipeline members. After `bg`, the pipeline resumed work while the shell accepted `echo ready`. After `fg` and Ctrl-C, the shell reaped both children and accepted `echo alive`. [Terminal tests](tests/task8_jobs_pty.py)
- **Filename expansion.** The names `two words.txt` and `alpha;1.txt` each reached the program as one argument through a pipeline. [Globbing tests](tests/task8_globbing.py)
- **Combined redirection.** With `saved` containing `KEEP` and `missing` absent, `touch ran < missing > saved` preserved the file. Reversing the two redirections truncated it. Neither command created `ran`. [Redirection tests](tests/task8_redirection.py)

## Contributions and sources

The [submission PDF](README.pdf) records the contribution accounts that Ahsan and Hanns still need to confirm. The [assignment brief](https://sarimbaig01.github.io/elec50014/Docs/Assignment1.html), [original shell implementation](https://github.com/HannsL2/SS-A1-group-23/commit/5caf45f4db22727152ff443a6cd8f7b3d04ed9e6) and [Task 3 acceptance checks](docs/task-3-checks.md) document the starting point.

## Assignment index

Each linked script runs from the checkout with `python3 -B tests/<script>.py ./s3` after building. The scripts create their own fixtures. To try the lecturer’s original examples, save the supplied [phrases.txt](https://raw.githubusercontent.com/sarimbaig01/elec50014/main/txt/phrases.txt) as `txt/phrases.txt`.

| Section | Behaviour | Runnable evidence |
| --- | --- | --- |
| 1 · Basic commands | External programs, arguments and shell exit | [Task 1–2 checks](tests/task12_reconstructed.py) |
| 2 · Redirection | Input, overwrite and append | [Task 1–2 checks](tests/task12_reconstructed.py) |
| 3 · Directory changes | Physical cwd in the prompt, `cd`, `cd -` | [Directory and prompt checks](tests/task3_reference.py) |
| 4 · Pipes | Concurrent stages and EOF | [Pipeline checks](tests/task4_pipes.py) |
| 5 · Batches | Left-to-right items with a wait for every pipeline stage | [Batch checks](tests/task5_batches.py) |
| 6 · Subshells | A group can change directory or exit locally | [Subshell checks](tests/task6_subshells.py) |
| 7 · Nested subshells | Each enclosing shell resumes at its own closing parenthesis | [Nested-group checks](tests/task7_nested.py) |
| 8 · Combined redirection | Input and output on one stage, in either order | [Redirection checks](tests/task8_redirection.py) |
| 8 · Filename globbing | Quote-aware `*` and `?` preserve argument boundaries | [Globbing checks](tests/task8_globbing.py) |
| 8 · Job control | Foreground and background pipelines, `jobs`, `fg` and `bg` | [Controlling-terminal checks](tests/task8_jobs_pty.py) |

## Try job control in a terminal

From the checkout on macOS or Linux, the lecturer’s build command is `gcc *.c -o s3`. For the strict C11 build and an interactive session, run the following commands.

```sh
cc -std=c11 -Wall -Wextra -Wpedantic -Werror s3main.c s3.c jobs.c -o s3
./s3
```

1. Type `sleep 60 | cat` and press Enter. Press **Ctrl-Z**. The prompt returns, and `jobs` shows one stopped pipeline. The number in brackets is its job ID.
2. Type `bg %1`, then `echo ready`. The shell prints `ready` while the pipeline runs. You can also start a new background job directly with `sleep 10 & echo next`.
3. Type `fg %1` and press **Ctrl-C**. The terminal interrupts the pipeline. At the returned prompt, `echo alive` runs in the original shell.

## Job syntax and lifetime

- An unquoted `&` after a command, group or whole pipeline starts it in the background. It can end the line or separate two items. Foreground items separated by `;` still run in order. A quoted `"&"` is one argument, and an ampersand in a pathname produced by globbing stays in that name.
- `jobs` lists active jobs with their stable IDs and running or stopped state. A pipeline stays listed while any stage is alive, even if its last stage has exited. Completed jobs are reaped while the interactive shell is idle and disappear from the list.
- `fg %N` brings job N to the foreground and resumes it if stopped. `bg %N` continues a stopped job while the shell keeps the terminal. With no argument, `fg` selects the active job with the highest ID and `bg` selects the stopped job with the highest ID.
- The interactive shell assigns one process group to each pipeline. Its nested shells and their commands share that group, so the terminal sends Ctrl-Z and Ctrl-C to the whole foreground job. When a job stops, the shell saves its terminal settings for the next `fg` and restores the shell’s own settings at the prompt. A foreground command that completes normally without using saved job settings can leave a deliberate change in effect, as `stty -echo` does. A background job that tries to read the terminal, such as `cat &`, normally stops until you foreground it.
- In `s3 -c`, piped sessions and nested shells, `&` and `jobs` work with a local job table. The first stage of a background pipeline reads from `/dev/null` unless given an input redirection. `fg` and `bg` require the top-level interactive shell to have a controlling terminal. A background `cd` or `exit` affects only its job.
- At `exit` or EOF, the shell sends its active jobs `SIGHUP` and `SIGCONT`, so stopped jobs can handle the hangup. It reaps its direct children and kills any that outlast the shutdown grace period. [Job states and terminal handoff](jobs.c)

On macOS 15 and 26.1, `/bin/cat &` stops on its terminal read. After `fg`, Apple’s `cat` reports `Interrupted system call` under both `s3` and native `/bin/sh`. On these systems, try `/usr/bin/perl -pe '' &` for a line copier that continues reading after `fg`. Press Ctrl-D on an empty line to finish. On Ubuntu, the same exercise works with system `cat`.

## Try filename expansion

From the checkout, the outer single quotes pass the command intact to `s3 -c`, so `s3` expands the wildcards.

```sh
shell="$PWD/s3"
fixture=$(mktemp -d "${TMPDIR:-/tmp}/s3-glob.XXXXXX")
touch "$fixture/raw*1.txt" "$fixture/raw*2.txt" "$fixture/rawX1.txt" "$fixture/raw*12.txt"
(cd "$fixture" && LC_ALL=C "$shell" -c 'printf "<%s>\n" "raw*"?.txt "*.txt" none-?.zzz')
```

Each line of stdout shows one argument between angle brackets.

```text
<raw*1.txt>
<raw*2.txt>
<*.txt>
<none-?.zzz>
```

The quoted star in `"raw*"?.txt` matches an actual star in the name. The unquoted question mark matches one character, so the two-digit suffix in `raw*12.txt` is too long.

## Filename expansion

- In a command name or argument, including an argument to `cd`, an unquoted `*` matches zero or more characters and an unquoted `?` matches one. A wildcard stays within its path component. Matching a leading dot requires a literal dot at the start of that component. For example, `logs/*/run?.txt` skips hidden directories under `logs`.
- Single and double quotes protect just the characters they enclose. Brackets and backslashes are literal characters. A pattern with no matches contributes its original word after quote removal.
- Each word expands in place. Its matches are sorted (the examples use `LC_ALL=C`). Separate words retain their order and may contribute the same pathname twice. Each matched pathname stays one argument, including embedded spaces, quotes or shell punctuation.
- Expansion happens when the command is about to run. Earlier `cd` and file creation in the same batch or subshell affect its matches. Syntax checking a group body leaves lookup to the executing shell.
- Redirection targets remain literal. In `echo mark > *.log`, the destination is a file named `*.log`, regardless of other logs in the directory.

## Combined redirection example

Use the same shell and fixture to reproduce the lecturer’s example.

```sh
printf '%s\n' pear Apple apple Apple > "$fixture/unsorted.txt"
printf '%s\n' 'This longer line should disappear completely.' > "$fixture/sorted.txt"
printf '%s\n' Apple Apple apple pear > "$fixture/expected.txt"
(cd "$fixture" && LC_ALL=C "$shell" -c 'sort < unsorted.txt > sorted.txt')
cmp "$fixture/expected.txt" "$fixture/sorted.txt"
```

Both `s3` and `cmp` finish silently on success. The file contains exactly `Apple\nApple\napple\npear\n` (each `\n` represents one newline).

## Redirection rules

Each stage accepts one input file (`<`) and one output file (`>` truncates, `>>` appends) in either order. Spaces around these operators are optional. For example, `printf x>out; printf y>>out; cat<out` prints `xy`. New output files use the shell’s inherited umask, and redirecting to an existing file preserves its permissions. Single or double quotes preserve operator characters, so `echo ">"` prints a literal greater-than sign. In `sort < "in > file" -r > "out < file"`, the quoted names each identify one file and `sort` receives `-r`. Ordinary arguments retain their order wherever redirections appear.

The shell checks the whole pipeline, including group bodies, before opening its files. Missing filenames, repeated redirections for the same stream and numbered redirections such as `2>errors` are syntax errors. In `echo 2 >out`, the space makes `2` an ordinary argument. Within each stage, files open from left to right. If `missing` does not exist, `touch ran < missing > saved` leaves `saved` alone. With `touch ran > saved < missing`, the shell creates or truncates `saved` first. Both commands stop before `touch` runs.

Files override the corresponding pipe connections on a stage. A parenthesised group takes its redirections after its closing parenthesis. For a standalone `cd` or `exit`, the shell opens the files before running the built-in. Relative filenames on `cd` resolve in the directory being left, and subsequent commands use the shell’s original streams. In an interactive shell, Ctrl-C cancels a built-in waiting for a FIFO peer during redirection and restores its original streams. Files already created or truncated keep those changes.

## How a group runs

To see which shell resumes after an inner `exit`, run this from the checkout after building. It prints `inner`, `outer` and `parent` on successive lines.

```sh
./s3 -c '((echo inner; exit; echo unreachable); echo outer); echo parent'
```

Run `./s3` for an interactive prompt. With `-c`, the command comes from one argument and stdin remains available to its programs. For example, `printf 'final byte' | ./s3 -c 'cat'` writes those ten bytes without adding a prompt or newline. The exit status of a completed foreground pipeline comes from its final stage. A batch reports the status of its final item, and a successful background launch returns zero immediately. An empty item leaves the preceding status intact.

An unquoted opening parenthesis starts a group at a stage boundary. The parser counts unquoted opening and closing parentheses. When the depth returns to zero, it has found the end of this shell’s group. It preserves the body, including inner parentheses, pipes and semicolons, for the child to parse.

The shell forks a stage, connects its streams and uses `execvp` to start another copy of `s3` with the body as an argument. The child applies the same parser to any nested group. Each shell inherits its enclosing shell’s working directory and history. A `cd` persists across commands in that shell, and an `exit` there returns control to its parent. [Batch parser and pipeline launcher](s3main.c)

Directory history is a directory file descriptor, so a group can use the parent's previous directory even if its pathname has changed. The child keeps its own copy across the shell-to-shell exec and restores close-on-exec before launching ordinary programs. The parent keeps its original history descriptor. To find itself after a directory change, `s3` resolves its executable path at startup on macOS and uses `/proc/self/exe` on Linux. [Subshell launch and history transfer](s3.c)

For `yes | (cat) | head -n 1; echo after`, the outer shell starts three stages. The middle shell passes its stdin and stdout to `cat`. Once `head` has read one line and exits, a subsequent write by `cat` receives `SIGPIPE`. The middle shell reaps `cat` and exits, closing its remaining read end of the first pipe. The next write by `yes` then receives `SIGPIPE`. The parent reaps all three stages before running `echo after`.

## Verify

Use Python 3 and an ordinary user account for the permissions suite. The tests create temporary fixtures. The job-control terminal suite starts its own controlling PTY and sends the terminal’s stop and interrupt characters. The 13 Task 1–2 checks reconstruct the original audit. The Task 5 lecturer example needs `tac` or `gtac` on `PATH`.

```sh
python3 -B tests/final_input.py ./s3
python3 -B tests/final_builtin_interrupt.py ./s3
python3 -B tests/final_smoke.py ./s3
python3 -B tests/task8_jobs_pty.py ./s3
python3 -B tests/task8_partial_stop.py ./s3
python3 -B tests/task8_jobs_commands.py ./s3
python3 -B tests/task8_globbing.py ./s3
python3 -B tests/task8_redirection.py ./s3
python3 -B tests/task7_nested.py ./s3
python3 -B tests/task6_subshells.py ./s3
python3 -B tests/task5_batches.py ./s3
python3 -B tests/task4_pipes.py ./s3
python3 -B tests/task3_reference.py ./s3
python3 -B tests/task3_deep.py ./s3
python3 -B tests/task3_permissions.py ./s3
python3 -B tests/task12_reconstructed.py ./s3
```

## Scope

A group occupies one stage. Multiple sibling groups can share a command line. Parentheses inside single or double quotes are literal characters. An empty group does nothing. Unmatched parentheses produce a diagnostic. Nesting depth is limited by the input length and available OS resources. Earlier completed batch items keep their effects.

A command line accepts up to 1,023 bytes, excluding the newline. The input loop waits for a newline or EOF before running the command. It discards an oversized line through its terminator, issues one diagnostic and can read the next line. The same byte limit applies to the command argument in `s3 -c`.

Each simple command accepts up to 127 tokens, including redirection operators and their filenames. After globbing, a simple command may pass up to 127 arguments, counting the command name, fixed arguments and matches together. Exceeding that limit produces a diagnostic before the command opens its redirection files. Leading, repeated and trailing semicolons are allowed. Brace and variable expansion, backslash escape syntax and conditional `&&` or `||` execution are outside this reference.

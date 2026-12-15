// The tools the model can call: bash, read, write, edit, apply_patch
// (patch.h), and the background jobs job_start, job_output, job_input and
// job_stop (jobs.h).
#pragma once

#include "util.h"

// Built-in definitions, before adding extensions at chat creation.
const char *tools_definitions_json(void);

// Runs one tool call and writes its result, for the model, to output. Bad
// arguments and failures become text in output for the model to read, so
// this returns false only when Phi itself fails (out of memory).
// attach gets the path of an image the result should carry, or stays empty.
// diff is an optional display-only preview, never part of the result.
// Jobs belong to the chat chat_id.
[[nodiscard]] bool tool_run(const char *name, const char *arguments, size_t arguments_length, const char *cwd,
                            const char *chat_id, const char *frozen_tools, Buf *output, Buf *attach, Buf *diff);

// What a call works on, for people: the command, the path, the files of a
// patch, or the job.
[[nodiscard]] bool tool_detail(const char *name, const char *arguments, size_t arguments_length, Buf *detail);

// A one-line description of a call for people: "bash  make", "read  x.c".
// May hold line breaks from a multi-line command; show the first line.
[[nodiscard]] bool tool_describe(const char *name, const char *arguments, size_t arguments_length, Buf *summary);

// Installs the Ctrl-C handler that stops a running bash command's whole
// process group before Phi exits.
void tools_install_interrupt_handler(void);

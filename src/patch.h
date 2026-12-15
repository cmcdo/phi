// apply_patch: edits several files at once, in the patch format the Codex
// models are trained on.
//
//   *** Begin Patch
//   *** Add File: PATH       then the file's lines, each after a +
//   *** Delete File: PATH
//   *** Update File: PATH    then hunks, after *** Move to: PATH to rename
//   *** End Patch
//
// A hunk starts with @@, optionally followed by a line to find first (a
// function's signature, say), and holds lines that start with a space
// (context), - (removed) or + (added). *** End of File after a hunk ties it
// to the end of the file. Hunks are found in order, matching exactly, then
// ignoring spaces at line ends, then at both ends.
//
// The whole patch is checked, and every new file content made, before any
// file is touched: a patch that fails anywhere changes nothing.
#pragma once

#include "util.h"

// Applies patch, with relative paths taken from cwd. What happened, for
// the model, goes to output; returns false only when Phi itself fails.
[[nodiscard]] bool patch_apply(const char *patch, size_t length, const char *cwd, Buf *output, Buf *diff);

// Display only: the replacement starts at first, with byte lengths old and replacement.
[[nodiscard]] bool edit_preview(Buf *diff, const Buf *before, const Buf *after, size_t first, size_t old,
                                size_t replacement);

// The paths a patch names, separated by commas, for showing a call.
[[nodiscard]] bool patch_paths(const char *patch, size_t length, Buf *out);

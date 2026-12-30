#include "test.h"
#include "jobs.h"
#include "patch.h"
#include "tools.h"

#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- apply_patch and jobs ---------------------------------------------------

static bool file_holds(const char *relative, const char *expected)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    Buf content;
    buf_init(&content, 1024 * 1024);
    bool same = read_file(path, &content, 1024 * 1024) && content.length == strlen(expected) &&
                (content.length == 0 || memcmp(content.data, expected, content.length) == 0);
    if (!same) {
        fprintf(stderr, "  %s holds \"%.*s\"; expected \"%s\"\n", relative, (int)content.length,
                content.data == nullptr ? "" : content.data, expected);
    }
    buf_free(&content);
    return same;
}

static bool file_exists(const char *relative)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    return access(path, F_OK) == 0;
}

static void put_file(const char *relative, const char *content)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s", test_directory, relative);
    CHECK(make_parent_directories(path));
    char message[512];
    CHECK(overwrite_file(path, content, strlen(content), message, sizeof message) == nullptr);
}

static bool patch(const char *text, Buf *output)
{
    return patch_apply(text, strlen(text), test_directory, output, nullptr);
}

void test_patch(void)
{
    Buf output;
    buf_init(&output, 1024 * 1024);

    // Adding a file, folders and all.
    Buf added;
    buf_init(&added, max_diff_bytes);
    const char create[] = "*** Begin Patch\n*** Add File: p/new.txt\n+a\n+\n+b\n*** End Patch\n";
    CHECK(patch_apply(create, strlen(create), test_directory, &output, &added));
    CHECK(text_is(&added, "+3 -0\n+1 a\n+2 \n+3 b\n"));
    buf_free(&added);
    CHECK(contains(&output, "Success. Updated the following files:\nA p/new.txt"));
    CHECK(file_holds("p/new.txt", "a\n\nb\n"));

    // A hunk with context, then one found after an @@ line, then lines
    // only added, at the end.
    put_file("p/code.c", "int a;\nint b;\nint c;\nint d;\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n@@\n int a;\n-int b;\n+int B;\n int c;\n"
                "@@ int c;\n int d;\n+int e;\n*** End Patch",
                &output));
    CHECK(contains(&output, "M p/code.c"));
    CHECK(file_holds("p/code.c", "int a;\nint B;\nint c;\nint d;\nint e;\n"));
    Buf preview;
    buf_init(&preview, max_diff_bytes);
    const char append[] = "*** Begin Patch\n*** Update File: p/code.c\n@@\n+int f;\n*** End Patch";
    CHECK(patch_apply(append, strlen(append), test_directory, &output, &preview));
    CHECK(text_is(&preview, "+1 -0\n 4 int d;\n 5 int e;\n+6 int f;\n"));
    buf_free(&preview);
    CHECK(file_holds("p/code.c", "int a;\nint B;\nint c;\nint d;\nint e;\nint f;\n"));
    // A first hunk may leave out its @@; numbers after @@ are ignored.
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n int a;\n-int B;\n+int b;\n@@ -5,2 +5,2 @@\n-int f;\n"
                "*** End Patch",
                &output));
    CHECK(file_holds("p/code.c", "int a;\nint b;\nint c;\nint d;\nint e;\n"));

    // Spaces at line ends do not stop a match; \r\n endings stay.
    put_file("p/spaces.txt", "x = 1;   \ny = 2;\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/spaces.txt\n-x = 1;\n+x = 3;\n y = 2;\n*** End Patch", &output));
    CHECK(file_holds("p/spaces.txt", "x = 3;\ny = 2;\n"));
    put_file("p/crlf.txt", "l1\r\nl2\r\n");
    CHECK(patch("*** Begin Patch\r\n*** Update File: p/crlf.txt\r\n l1\r\n-l2\r\n+L2\r\n*** End Patch\r\n", &output));
    CHECK(file_holds("p/crlf.txt", "l1\r\nL2\r\n"));

    // *** End of File ties a hunk to the end.
    put_file("p/twice.txt", "a\nb\na\nb\n");
    CHECK(patch("*** Begin Patch\n*** Update File: p/twice.txt\n a\n-b\n+c\n*** End of File\n*** End Patch", &output));
    CHECK(file_holds("p/twice.txt", "a\nb\na\nc\n"));

    // Any failure changes nothing.
    CHECK(patch("*** Begin Patch\n*** Add File: p/second.txt\n+x\n*** Update File: p/code.c\n@@\n-int zzz;\n"
                "+int y;\n*** End Patch",
                &output));
    CHECK(contains(&output, "error: p/code.c: the hunk at line 5 does not match the file"));
    CHECK(contains(&output, "int zzz;") && contains(&output, "Nothing was changed."));
    CHECK(!file_exists("p/second.txt"));
    CHECK(patch("*** Update File: p/code.c\n*** End Patch", &output) && contains(&output, "*** Begin Patch"));
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n-int a;\n", &output) && contains(&output, "*** End Patch"));
    CHECK(patch("*** Begin Patch\n*** Delete File: p/new.txt\n*** Delete File: p/new.txt\n*** End Patch", &output));
    CHECK(contains(&output, "appears twice") && file_exists("p/new.txt"));
    CHECK(patch("*** Begin Patch\n*** Delete File: p/none.txt\n*** End Patch", &output) &&
          contains(&output, "error: p/none.txt: No such file"));
    CHECK(patch("*** Begin Patch\n*** Frobnicate: x\n*** End Patch", &output) && contains(&output, "line 2: expected"));
    CHECK(patch("*** Begin Patch\n*** Add File: p/bad.txt\nno plus\n*** End Patch", &output) &&
          contains(&output, "every line starts with +") && !file_exists("p/bad.txt"));
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n@@ int nowhere;\n+x\n*** End Patch", &output) &&
          contains(&output, "cannot find the line \"int nowhere;\""));

    // Renaming with a change, and deleting, together.
    CHECK(patch("*** Begin Patch\n*** Update File: p/code.c\n*** Move to: p/sub/moved.c\n@@\n int e;\n+int z;\n"
                "*** Delete File: p/new.txt\n*** End Patch",
                &output));
    CHECK(contains(&output, "M p/sub/moved.c\nD p/new.txt"));
    CHECK(!file_exists("p/code.c") && !file_exists("p/new.txt"));
    CHECK(file_holds("p/sub/moved.c", "int a;\nint b;\nint c;\nint d;\nint e;\nint z;\n"));

    // Through the tool: shown by its files.
    const char call[] = "{\"input\":\"*** Begin Patch\\n*** Update File: p/twice.txt\\n-c\\n+d\\n"
                        "*** Add File: p/third.txt\\n+3\\n*** End Patch\"}";
    Buf summary;
    buf_init(&summary, 4096);
    CHECK(tool_describe("apply_patch", call, strlen(call), &summary));
    CHECK(strcmp(summary.data, "apply_patch p/twice.txt, p/third.txt") == 0);
    CHECK(run_tool("apply_patch", call, &output) && contains(&output, "Success."));
    CHECK(file_holds("p/twice.txt", "a\nb\na\nd\n") && file_holds("p/third.txt", "3\n"));
    buf_free(&summary);
    buf_free(&output);
}

void test_jobs(void)
{
    Buf output;
    buf_init(&output, 1024 * 1024);
    const char *id = "jobs-test";

    // A job that ends at once: its output and exit come back with it.
    CHECK(job_start(id, test_directory, "echo hello; echo oops >&2", &output));
    CHECK(contains(&output, "Started job 1.") && contains(&output, "hello\n") && contains(&output, "oops\n"));
    CHECK(contains(&output, "[job 1: exited with code 0]"));
    CHECK(job_output(id, 1, 0, &output) && contains(&output, "(no new output)"));

    // Input, then stopping.
    CHECK(job_start(id, test_directory, "cat", &output) && contains(&output, "[job 2: running]"));
    JobView view;
    CHECK(job_preview(id, 2, &view, nullptr) && view.running);
    CHECK(job_input(id, 2, "ping\n", 5, &output) && contains(&output, "ping\n"));
    CHECK(contains(&output, "[job 2: running]"));
    CHECK(job_stop(id, 2, &output) && contains(&output, "[job 2: killed by signal 15]"));
    CHECK(job_input(id, 2, "x", 1, &output) && contains(&output, "error: job 2 is not running"));

    // Waiting for the end.
    CHECK(job_start(id, test_directory, "sleep 1.5; echo late; exit 3", &output));
    CHECK(contains(&output, "[job 3: running]"));
    for (int i = 0; i < 200; i++) {
        bool available = job_preview(id, 3, &view, nullptr);
        if (!available || !view.running) {
            break;
        }
        usleep(20000);
    }
    Buf preview;
    buf_init(&preview, 4096);
    CHECK(job_preview(id, 3, &view, &preview) && !view.running && view.code == 3);
    CHECK(view.elapsed_ms >= 1000 && text_is(&preview, "late\n"));
    buf_free(&preview);
    CHECK(job_output(id, 3, 10, &output) && contains(&output, "late\n"));
    CHECK(contains(&output, "[job 3: exited with code 3]"));

    // Much output: the start and end of what is new, and only the last
    // 4 MiB is kept.
    Buf seen;
    buf_init(&seen, 1024 * 1024);
    CHECK(job_start(id, test_directory, "head -c 5000000 /dev/zero | tr '\\0' a; echo; echo END", &output));
    CHECK(buf_append(&seen, output.data, output.length));
    CHECK(job_output(id, 4, 10, &output) && buf_append(&seen, output.data, output.length));
    CHECK(contains(&seen, "earlier bytes were dropped") && contains(&seen, "bytes omitted"));
    CHECK(contains(&seen, "END\n") && contains(&seen, "[job 4: exited with code 0]"));
    CHECK(seen.length < 100 * 1024);
    buf_free(&seen);
    char path[600];
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs/4/output", test_directory);
    struct stat info;
    CHECK(stat(path, &info) == 0 && (size_t)info.st_size <= 4 * 1024 * 1024);

    // The list, and jobs that are not there.
    CHECK(job_output(id, 0, 0, &output));
    CHECK(contains(&output, "[job 1: exited with code 0]  echo hello; echo oops >&2\n"));
    CHECK(contains(&output, "[job 2: killed by signal 15]  cat\n"));
    CHECK(job_output(id, 99, 0, &output) && contains(&output, "error: there is no job 99"));
    CHECK(job_output(id, 1, 601, &output) && contains(&output, "error: wait_s"));

    // Shown by number.
    Buf summary;
    buf_init(&summary, 4096);
    const char call[] = "{\"job\":3,\"wait_s\":1}";
    CHECK(tool_describe("job_output", call, strlen(call), &summary) && strcmp(summary.data, "job_output job 3") == 0);
    buf_free(&summary);

    // Deleting the chat kills its jobs.
    CHECK(job_start(id, test_directory, "sleep 100", &output) && contains(&output, "[job 5: running]"));
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs/5/state", test_directory);
    Buf state;
    buf_init(&state, 256);
    long long group = 0;
    CHECK(read_file(path, &state, 256) && sscanf(state.data, "%lld", &group) == 1 && group > 1);
    buf_free(&state);
    CHECK(jobs_delete(id));
    snprintf(path, sizeof path, "%s/state/phi2/chats/jobs-test.jobs", test_directory);
    CHECK(access(path, F_OK) != 0);
    CHECK(kill(-(pid_t)group, 0) != 0 && errno == ESRCH);
    // The shell exits first. Its child holds the output pipe open.
    CHECK(job_start(id, test_directory, "sleep 60 & echo started", &output));
    CHECK(contains(&output, "children still running"));
    CHECK(job_stop(id, 1, &output));
    CHECK(!contains(&output, "still running") && contains(&output, "exited with code 0"));
    CHECK(job_start(id, test_directory, "sleep 60 & echo started", &output));
    CHECK(contains(&output, "children still running"));
    CHECK(jobs_delete(id));
    buf_free(&output);
}

void test_tools(void)
{
    Buf output;
    buf_init(&output, 64 * 1024);

    CHECK(run_tool("bash", "{\"command\":\"echo hi; exit 3\"}", &output));
    CHECK(text_is(&output, "hi\n[exit code 3]"));

    // A command that closes its output and keeps running is still timed out.
    long long started_ms = monotonic_ms();
    CHECK(run_tool("bash", "{\"command\":\"exec >&- 2>&-; sleep 30\",\"timeout_s\":1}", &output));
    CHECK(contains(&output, "[killed after the 1 s timeout]"));
    CHECK(monotonic_ms() - started_ms < 3000);

    // A background job holding the pipe open does not keep the call waiting.
    started_ms = monotonic_ms();
    CHECK(run_tool("bash", "{\"command\":\"sleep 30 & echo started\"}", &output));
    CHECK(text_is(&output, "started\n[exit code 0]"));
    CHECK(monotonic_ms() - started_ms < 3000);

    // Long output keeps its first and last 16 KiB.
    CHECK(run_tool("bash", "{\"command\":\"head -c 100000 /dev/zero | tr '\\\\0' a; echo; echo END\"}", &output));
    CHECK(contains(&output, "bytes omitted"));
    CHECK(contains(&output, "END\n[exit code 0]"));
    CHECK(output.length < 33 * 1024);

    CHECK(run_tool("bash", "{\"command\":\"true\",\"timeout_s\":0}", &output));
    CHECK(contains(&output, "error: timeout_s"));

    CHECK(run_tool("write", "{\"path\":\"sub/f.txt\",\"content\":\"one\\ntwo\\nthree\\ntwo\\n\"}", &output));
    CHECK(contains(&output, "wrote 18 bytes"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\",\"offset\":2,\"limit\":2}", &output));
    CHECK(text_is(&output, "     2\ttwo\n     3\tthree\n"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\",\"offset\":9}", &output));
    CHECK(contains(&output, "the file has 4 lines"));

    CHECK(run_tool("edit", "{\"path\":\"sub/f.txt\",\"old_text\":\"two\",\"new_text\":\"2\"}", &output));
    CHECK(contains(&output, "occurs 2 times"));
    CHECK(run_tool("edit", "{\"path\":\"sub/f.txt\",\"old_text\":\"three\\ntwo\",\"new_text\":\"3\\n2\"}", &output));
    CHECK(contains(&output, "replaced 1 occurrence"));
    CHECK(run_tool("read", "{\"path\":\"sub/f.txt\"}", &output));
    CHECK(text_is(&output, "     1\tone\n     2\ttwo\n     3\t3\n     4\t2\n"));

    fprintf(stderr, "(expected messages from failing tool calls follow)\n");
    CHECK(run_tool("edit", "{\"path\":\"missing.txt\",\"old_text\":\"a\",\"new_text\":\"b\"}", &output));
    CHECK(contains(&output, "does not exist"));
    CHECK(run_tool("read", "{\"path\":\"missing.txt\"}", &output));
    CHECK(contains(&output, "error: cannot open"));
    CHECK(run_tool("read", "{\"offset\":1}", &output));
    CHECK(contains(&output, "missing argument path"));
    CHECK(run_tool("read", "not json", &output));
    CHECK(contains(&output, "not valid JSON"));
    CHECK(run_tool("dance", "{}", &output));
    CHECK(contains(&output, "no tool named dance"));
    const char *names[] = {"read", "write", "edit", "bash", "job_start", "apply_patch"};
    const char *keys[] = {"path", "path", "path", "command", "command", "input"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char args[128];
        snprintf(args, sizeof args, "{\"%s\":\"\"}", keys[i]);
        CHECK(run_tool(names[i], args, &output) && contains(&output, "must not be empty"));
        snprintf(args, sizeof args, "{\"%s\":\"a\\u0000b\"}", keys[i]);
        CHECK(run_tool(names[i], args, &output) && contains(&output, "null byte"));
    }
    CHECK(run_tool("write", "{\"path\":\"empty\",\"content\":\"\"}", &output));
    char empty_path[512];
    snprintf(empty_path, sizeof empty_path, "%s/empty", test_directory);
    Buf empty;
    buf_init(&empty, 16);
    CHECK(read_file(empty_path, &empty, 16) && empty.data != nullptr && empty.data[0] == '\0');
    buf_free(&empty);
    buf_free(&output);
}

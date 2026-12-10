#include "highlight.h"
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void expect(const char *line, const char *digits)
{
    uint8_t colors[4096];
    size_t length = strlen(line);
    assert(strlen(digits) == length);
    assert(binit_highlight(line, length, colors));
    for (size_t n = 0; n < length; ++n)
        if (colors[n] != (uint8_t)(digits[n] - '0')) {
            fprintf(stderr, "%s: byte %zu is %d, want %c\n", line, n, colors[n], digits[n]);
            assert(0);
        }
}

static const char *alias_fixture(const char *word, size_t length)
{
    if (length == 1 && word[0] == 'g') return "git";
    if (length == 5 && !memcmp(word, "pacup", 5)) return "sudo pacman -Syu";
    if (length == 3 && !memcmp(word, "duh", 3)) return "du -sh * | sort -h";
    if (length == 2 && !memcmp(word, "ls", 2)) return "ls --color=auto";
    if (length == 4 && !memcmp(word, "dots", 4)) return "git --git-dir=$HOME/.dotfiles --work-tree=$HOME";
    return NULL;
}

/* Colors are written one character each, 0-9 then a-j; tokens as role letter, start and end. */
static void expect_extended_with(const char *line, size_t cursor, const char *digits,
                                 const char *tokens, const char *extra_subcommands)
{
    static const char roles[] = "cpaqos", scale[] = "0123456789abcdefghij";
    uint8_t colors[4096];
    struct binit_highlight_tokens found;
    size_t length = strlen(line);
    assert(strlen(digits) == length);
    binit_highlight_clear();
    assert(binit_highlight_extended(line, length, cursor, colors, &found, alias_fixture, extra_subcommands));
    for (size_t n = 0; n < length; ++n)
        if (scale[colors[n]] != digits[n]) {
            fprintf(stderr, "%s: byte %zu is %c, want %c\n", line, n, scale[colors[n]], digits[n]);
            assert(0);
        }
    char listed[512] = "";
    for (size_t i = 0; i < found.count; ++i) {
        size_t used = strlen(listed);
        snprintf(listed + used, sizeof listed - used, "%s%c%u-%u", i ? " " : "", roles[found.items[i].role],
                 found.items[i].start, found.items[i].end);
    }
    if (strcmp(listed, tokens) != 0) {
        fprintf(stderr, "%s: tokens %s, want %s\n", line, listed, tokens);
        assert(0);
    }
}

static void expect_extended(const char *line, size_t cursor, const char *digits, const char *tokens)
{
    expect_extended_with(line, cursor, digits, tokens, NULL);
}

static void expect_incremental(const char *prefix, const char *line)
{
    uint8_t first[4096], second[4096];
    size_t length = strlen(line);
    binit_highlight_clear();
    assert(binit_highlight(prefix, strlen(prefix), first));
    assert(binit_highlight(line, length, first));
    binit_highlight_clear();
    assert(binit_highlight(line, length, second));
    assert(!memcmp(first, second, length));
}

static void expect_error_range(const char *line, size_t start, size_t end)
{
    uint8_t colors[4096];
    size_t length = strlen(line);
    assert(binit_highlight(line, length, colors));
    binit_highlight_errors(line, length, colors);
    for (size_t i = 0; i < length; ++i) {
        bool want = start < end && i >= start && i < end;
        if ((colors[i] == HL_SYNTAX_ERROR) != want) {
            fprintf(stderr, "error mark mismatch in \"%s\" at byte %zu: got %d, want %d\n",
                    line, i, colors[i] == HL_SYNTAX_ERROR, want);
            assert(0);
        }
    }
}

static void expect_error(const char *line, size_t marked)
{
    if (marked == (size_t)-1) expect_error_range(line, 0, 0);
    else expect_error_range(line, marked, marked + 1);
}

int main(void)
{
    const char *cases[] = {"echo 'hello'", "echo ${ printf x; }", "case x in x) : ;;& esac", "cat <<EOF\nbody\nEOF\n", "echo café"};
    uint8_t colors[4096];
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        size_t length = strlen(cases[i]);
        assert(binit_highlight(cases[i], length, colors));
        assert(colors[0] == (i == 2 ? 5 : 3));
        for (size_t n = 0; n < length; ++n) assert(colors[n] <= 5);
    }
    expect("for f in a b; do echo \"$f\"", "5550" "4" "0" "55" "000000" "55" "0" "3333" "0" "2242");
    expect("while true; do sleep 1", "55555" "0" "3333" "00" "55" "0" "33333" "00");
    expect("if [[ -n $HOME ]]; then ls", "55" "0" "55" "00000" "4444" "0" "55" "00" "5555" "0" "33");
    expect("echo $'a\\n' $\"b\"", "3333" "0" "222222" "0" "0222");
    expect("if true; then ec", "55" "0" "3333" "00" "5555" "0" "33");
    expect("echo \"open", "3333" "0" "22222");
    expect("echo 'open", "3333" "0" "22222");
    expect("echo \"open $HOME", "3333" "0" "2222222" "4444");
    expect("echo for", "3333" "0" "000");
    expect("echo hi; ls", "3333" "00000" "33");
    expect_incremental("for f in a b; do ec", "for f in a b; do echo \"$f\"");
    expect_incremental("echo \"op", "echo \"open $HOME");
    expect_error("echo x | | cat", 9);
    expect_error("echo x ||| cat", 9);
    expect_error("echo x |", (size_t)-1);
    expect_error("if true; then", (size_t)-1);
    expect_error("echo 'open", (size_t)-1);
    expect_error("echo \"| |\"", (size_t)-1);
    expect_error("cat <<EOF\nbody\n", (size_t)-1);
    /* Tree-sitter AST error detection works with quotes, logical ops, and stray closers. */
    expect_error("echo \"hi\" | | cat", 12);
    expect_error_range("echo a && && echo b", 10, 12);
    expect_error("echo a ; ; echo b", 9);
    expect_error("echo a )", 7);
    expect_error_range("echo a; fi", 8, 10);
    expect_error("echo a > | cat", 9);
    expect_error("echo $(ls", (size_t)-1);
    /* Precommands name the command after their options and values. */
    expect_extended("sudo -u root systemctl status", 29, "3333" "0" "dd" "000000" "333333333" "0" "iiiiii",
                    "c0-4 a8-12 c13-22");
    expect_extended("env -u X FOO=1 make", 0, "333" "0" "dd" "000" "444" "000" "3333", "c0-3 a7-8 c15-19");
    expect_extended("timeout 5 git log", 0, "3333333" "000" "333" "0" "iii", "c0-7 c10-13");
    expect_extended("command -v ls", 0, "3333333" "0" "dd" "0" "33", "c0-7 c11-13");
    /* General CLI schemas: docker, kubectl, cargo, binit, user BINIT_SUBCOMMANDS, dynamic candidates. */
    expect_extended("kubectl -n prod get pods", 0, "3333333" "0" "dd" "000000" "iii" "00000", "c0-7 a11-15 a20-24");
    expect_extended("docker -H unix:///tmp/d.sock compose up", 0,
                    "333333" "0" "dd" "00000000000000000000" "iiiiiii" "000", "c0-6 a10-28 a37-39");
    expect_extended("cargo clippy --all-targets", 0, "33333" "0" "iiiiii" "0" "ddddddddddddd", "c0-5");
    expect_extended("git myalias foo", 0, "333" "00000000" "0000", "c0-3 s4-11 a12-15");
    expect_extended_with("mytool deploy prod", 0, "333333" "0" "iiiiii" "00000", "c0-6 a14-18",
                         "mytool:build,deploy");
    expect_extended_with("customctl anything arg", 0, "333333333" "0" "iiiiiiii" "0000", "c0-9 a19-22",
                         "customctl:*");
    /* Aliases are read through to the words they expand to. */
    expect_extended("g status", 0, "3" "0" "iiiiii", "c0-1");
    expect_extended("pacup foo", 0, "33333" "0000", "c0-5 a6-9");
    expect_extended("dots status", 0, "3333" "0" "iiiiii", "c0-4");
    expect_extended("git --git-dir=$H log", 0, "333" "0" "dddddddddddd" "0" "iii", "c0-3");
    expect_extended("duh dir", 0, "333" "0000", "c0-3 a4-7");
    expect_extended("ls -la /tmp", 0, "33" "0" "ddd" "00000", "c0-2 a7-11");
    /* Redirections: a read file, a written file and a duplicated descriptor. */
    expect_extended("cat < in.txt", 0, "333" "0" "g" "0000000", "c0-3 p6-12");
    expect_extended("echo hi > new.txt", 0, "3333" "0000" "g" "00000000", "c0-4 a5-7 o10-17");
    expect_extended("echo a 2>&1", 0, "3333" "000" "ggg" "g", "c0-4 a5-6");
    expect_extended("cat <<EOF", 9, "333" "0" "gg" "000", "c0-3");
    /* Tests, arithmetic and functions. */
    expect_extended("[[ -f a.txt ]]", 4, "55" "0" "dd" "0000000" "55", "a6-11");
    expect_extended("echo $((x+1))", 0, "3333" "0" "fff" "4" "00" "ff", "c0-4");
    expect_extended("f() { :; }", 0, "7" "00000" "3" "000", "c6-7");
    /* The word being typed is looked up as the start of a name. */
    expect_extended("cat fi", 6, "333" "000", "c0-3 q4-6");
    binit_highlight_clear();
    return 0;
}

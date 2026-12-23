#include "shell_parse.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char *fixture_alias(const char *word, size_t length)
{
    if (length == 1 && word[0] == 'g') return "git";
    if (length == 1 && word[0] == 's') return "sudo ";
    if (length == 5 && !memcmp(word, "pacup", 5)) return "sudo pacman -Syu";
    if (length == 2 && !memcmp(word, "ls", 2)) return "ls --color=auto";
    if (length == 3 && !memcmp(word, "bad", 3)) return "if true; then";
    return NULL;
}

static void check_cmd(const char *line, size_t point, bool cmd_pos, const char *cmd, const char *arg0)
{
    struct binit_command_context ctx;
    assert(binit_analyze_command(line, strlen(line), point, fixture_alias, "mywrap", &ctx));
    if (ctx.command_position != cmd_pos || strcmp(ctx.command, cmd) != 0 ||
        strcmp(ctx.first_args[0], arg0) != 0) {
        fprintf(stderr, "line='%s' point=%zu: got pos=%d cmd='%s' arg0='%s', want pos=%d cmd='%s' arg0='%s'\n",
                line, point, ctx.command_position, ctx.command, ctx.first_args[0], cmd_pos, cmd, arg0);
        assert(0);
    }
}

int main(void)
{
    /* Basic command position and precommands */
    check_cmd("gi", 2, true, "", "");
    check_cmd("sudo gi", 7, true, "", "");
    check_cmd("sudo -u root gi", 15, true, "", "");
    check_cmd("sudo -u ro", 10, false, "", "");
    check_cmd("timeout 5 gi", 12, true, "", "");
    check_cmd("timeout 5", 9, false, "", "");
    check_cmd("env -u X FOO=1 gi", 17, true, "", "");
    check_cmd("FOO=1 BAR=2 gi", 14, true, "", "");
    check_cmd("if true; then gi", 16, true, "", "");
    check_cmd("mywrap gi", 9, true, "", "");
    check_cmd("echo a | sudo -u root git commit -m \"a | b\" --", 46, false, "git", "commit");
    check_cmd("s ls -", 6, false, "ls", "");
    check_cmd("g commit --a", 12, false, "git", "commit");
    check_cmd("pacup --noconfirm", 17, false, "pacman", "");
    check_cmd("ls -la", 6, false, "ls", "");

    /* A closed substitution is one word of the command around it */
    check_cmd("echo $(date) fo", 15, false, "echo", "");
    check_cmd("vim $(git ls-files) --cl", 24, false, "vim", "");
    check_cmd("git -C $(pwd)/x commit --am", 27, false, "git", "/x");
    check_cmd("diff <(sort a) <(sort b) --br", 29, false, "diff", "");
    check_cmd("x=$(date) gi", 12, true, "", "");
    check_cmd("cat > $(tty) fi", 15, false, "cat", "");
    check_cmd("echo $(git commit --am", 22, false, "git", "commit");
    check_cmd("echo a$(git commit --am", 23, false, "git", "commit");
    check_cmd("echo $(cat $(ls x) y", 20, false, "cat", "");
    check_cmd("echo $((1 + 2)) fo", 18, false, "echo", "");
    check_cmd("(cd x; ls) && gi", 16, true, "", "");
    check_cmd("$(printf /usr)/bin/git commit --am", 34, false, "git", "commit");
    check_cmd("vim $(ls)#x --cl", 16, false, "vim", "");
    check_cmd("echo $(case x in a) git commit --am", 35, false, "git", "commit");
    check_cmd("echo $(case x in a|b) ls;; c) git commit --am", 45, false, "git", "commit");
    check_cmd("echo $(case x in (a) ls;; esac) --fl", 36, false, "echo", "");
    check_cmd("echo $(case x in a) ls;; esac; ls) --fl", 39, false, "echo", "");
    char many[1024] = "git add";
    for (int i = 0; i < 80; ++i) strcat(many, " file");
    size_t plain = strlen(many);
    strcat(many, " $(date) --in");
    check_cmd(many, strlen(many), false, "git", "add");
    strcpy(many + plain, " --in");
    check_cmd(many, strlen(many), false, "git", "add");
    check_cmd("f() { gi", 8, true, "", "");
    check_cmd("case x in a) gi", 15, true, "", "");
    check_cmd("echo $(date; gi", 15, true, "", "");

    /* Redirections & arithmetic */
    struct binit_command_context ctx;
    assert(binit_analyze_command("echo x >&gco", 12, 12, NULL, NULL, &ctx));
    assert(!ctx.command_position && ctx.after_redirect);
    assert(binit_analyze_command("echo $(( gco", 12, 12, NULL, NULL, &ctx));
    assert(ctx.in_arithmetic && !ctx.command_position);
    assert(binit_analyze_command("echo a\\;gco", 11, 11, NULL, NULL, &ctx));
    assert(!ctx.command_position && ctx.word_start == 5);
    assert(binit_analyze_command("echo 'gco", 9, 9, NULL, NULL, &ctx));
    assert(ctx.in_quote && ctx.quote_char == '\'');

    /* Alias reshaping */
    assert(binit_alias_reshapes_str("bad", "if true; then", fixture_alias));
    assert(!binit_alias_reshapes_str("g", "git", fixture_alias));
    assert(!binit_alias_reshapes_str("ls", "ls --color=auto", fixture_alias));

    /* Word splitting with quotes and tabs */
    char buf[256];
    const char *words[16];
    bool trailing = false;
    size_t n = binit_split_words("git\tcommit -m \"hello world\" ", 28, buf, sizeof buf, words, 16, &trailing);
    assert(n == 4 && trailing);
    assert(strcmp(words[0], "git") == 0);
    assert(strcmp(words[1], "commit") == 0);
    assert(strcmp(words[2], "-m") == 0);
    assert(strcmp(words[3], "hello world") == 0);

    /* Literal unescaping */
    char lit[64];
    bool quoted = false;
    assert(binit_unescape_literal("'hello world'", "'hello world'" + 13, lit, sizeof lit, &quoted));
    assert(quoted && strcmp(lit, "hello world") == 0);
    assert(binit_unescape_literal("my\\ dir", "my\\ dir" + 7, lit, sizeof lit, &quoted));
    assert(quoted && strcmp(lit, "my dir") == 0);
    assert(!binit_unescape_literal("\"$HOME\"", "\"$HOME\"" + 7, lit, sizeof lit, &quoted));

    return 0;
}

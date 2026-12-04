#include "highlight.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <tree_sitter/api.h>

extern const TSLanguage *tree_sitter_bash(void);
static TSParser *parser;
static TSTree *previous;
static char *previous_line;
static uint32_t previous_length;

struct bracket {
    uint16_t start;
    uint8_t width;
    char kind;
};

struct decoration {
    struct binit_highlight_tokens *tokens;
    binit_highlight_alias_fn alias;
    size_t cursor, depth, overflow;
    struct bracket brackets[128];
    struct bracket opening, closing;
};

/* Commands that run the command named by a later word. `values` lists the short options whose value
   is the next word; `positionals` counts the operands before the command, as timeout's duration. */
struct precommand {
    const char *name, *values;
    unsigned char positionals;
    bool assignments;
};

static const struct precommand precommands[] = {
    {"builtin", "", 0, false}, {"chronic", "", 0, false}, {"command", "", 0, false},
    {"doas", "Cu", 0, false}, {"eatmydata", "", 0, false}, {"env", "CPSu", 0, true},
    {"exec", "a", 0, false}, {"flock", "Ew", 1, false}, {"ionice", "cnp", 0, false},
    {"nice", "n", 0, false}, {"nohup", "", 0, false}, {"pkexec", "u", 0, false},
    {"setsid", "", 0, false}, {"stdbuf", "eio", 0, false}, {"sudo", "CDghprRtTuU", 0, true},
    {"taskset", "", 1, false}, {"time", "", 0, false}, {"timeout", "ks", 1, false},
    {"unbuffer", "", 0, false}, {"watch", "n", 0, false}, {"xargs", "adEILnPs", 0, false},
};

/* Where a simple command's words stand: before `--`, after `git` (whose first non-option word is a
   subcommand), or after a precommand whose command word has not come yet. */
struct command_state {
    bool options, git, git_value, pre_value;
    const struct precommand *pre;
    unsigned char positionals;
};

static TSPoint point_at(const char *line, uint32_t length)
{
    TSPoint point = {0, 0};
    for (uint32_t i = 0; i < length; ++i) {
        if (line[i] == '\n') {++point.row; point.column = 0;}
        else ++point.column;
    }
    return point;
}

void binit_highlight_clear(void)
{
    if (previous) ts_tree_delete(previous);
    if (parser) ts_parser_delete(parser);
    free(previous_line);
    previous = NULL;
    parser = NULL;
    previous_line = NULL;
    previous_length = 0;
}

static uint8_t node_color(const char *type)
{
    if (!strcmp(type, "comment")) return 1;
    if (!strcmp(type, "string") || !strcmp(type, "raw_string") || !strcmp(type, "heredoc_body") ||
        !strcmp(type, "ansi_c_string") || !strcmp(type, "translated_string")) return 2;
    if (!strcmp(type, "command_name")) return 3;
    if (!strcmp(type, "variable_name")) return 4;
    const char *keywords[] = {"case", "do", "done", "elif", "else", "esac", "fi", "for", "function", "if", "in", "select", "then", "until", "while"};
    for (size_t i = 0; i < sizeof(keywords) / sizeof(*keywords); ++i)
        if (!strcmp(type, keywords[i])) return 5;
    return 0;
}

static bool same(const char *left, const char *right)
{
    return strcmp(left, right) == 0;
}

static void range(TSNode node, uint8_t color, uint8_t *colors, uint32_t length)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    if (start < end && end <= length) memset(colors + start, color, end - start);
}

static void token(struct decoration *extra, TSNode node, enum binit_highlight_role role)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    struct binit_highlight_tokens *tokens = extra->tokens;
    if (tokens->count == BINIT_HIGHLIGHT_TOKENS || start >= end || end > BINIT_HIGHLIGHT_LIMIT) return;
    tokens->items[tokens->count++] = (struct binit_highlight_token){(uint16_t)start, (uint16_t)end, role};
}

static void delimiters(struct decoration *extra, TSNode node)
{
    const char *type = ts_node_type(node);
    static const char *pairs[][2] = {{"(", ")"}, {"[", "]"}, {"{", "}"}, {"[[", "]]"}, {"((", "))"}};
    for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); ++i) {
        bool opens = same(type, pairs[i][0]);
        if (i == 0)
            opens = opens || same(type, "$(") || same(type, "<(") || same(type, ">(");
        if (i == 2) opens = opens || same(type, "${");
        if (!opens && !same(type, pairs[i][1])) continue;
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        if (start >= end || end > BINIT_HIGHLIGHT_LIMIT || end - start > 2) return;
        struct bracket here = {(uint16_t)start, (uint8_t)(end - start), (char)i};
        if (opens) {
            if (extra->depth == sizeof(extra->brackets) / sizeof(*extra->brackets)) ++extra->overflow;
            else extra->brackets[extra->depth++] = here;
        } else if (extra->overflow) {
            --extra->overflow;
        } else if (extra->depth) {
            struct bracket previous_bracket = extra->brackets[--extra->depth];
            size_t cursor = extra->cursor;
            if (previous_bracket.kind == here.kind &&
                ((cursor >= start && cursor <= end) ||
                 (cursor >= previous_bracket.start && cursor <= (size_t)previous_bracket.start + previous_bracket.width))) {
                extra->opening = previous_bracket;
                extra->closing = here;
            }
        }
        return;
    }
}

static bool word_equals(TSNode node, const char *line, const char *word)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    return end >= start && strlen(word) == end - start && memcmp(line + start, word, end - start) == 0;
}

static bool text_equals(const char *text, size_t length, const char *word)
{
    return strlen(word) == length && memcmp(text, word, length) == 0;
}

static bool git_subcommand(const char *word, size_t length)
{
    static const char *const commands[] = {
        "add", "am", "apply", "archive", "backfill", "bisect", "blame", "branch", "bundle", "cat-file",
        "checkout", "cherry", "cherry-pick", "clean", "clone", "commit", "config", "describe", "diff",
        "difftool", "fetch", "format-patch", "fsck", "gc", "grep", "help", "init", "lfs", "log",
        "ls-files", "ls-remote", "ls-tree", "maintenance", "merge", "mergetool", "mv", "notes", "prune",
        "pull", "push", "range-diff", "rebase", "reflog", "remote", "reset", "restore", "rev-list",
        "rev-parse", "revert", "rm", "shortlog", "show", "sparse-checkout", "stash", "status",
        "submodule", "switch", "tag", "version", "worktree"
    };
    for (size_t i = 0; i < sizeof(commands) / sizeof(*commands); ++i)
        if (text_equals(word, length, commands[i])) return true;
    return false;
}

static const struct precommand *find_precommand(const char *word, size_t length)
{
    for (size_t i = 0; i < sizeof precommands / sizeof *precommands; ++i)
        if (text_equals(word, length, precommands[i].name)) return &precommands[i];
    return NULL;
}

/* The length of NAME in NAME=value, as env and sudo accept before the command, or 0. */
static size_t assignment_name(const char *word, size_t length)
{
    size_t i = 0;
    while (i < length && (word[i] == '_' || (word[i] >= 'a' && word[i] <= 'z') || (word[i] >= 'A' && word[i] <= 'Z') ||
                          (i && word[i] >= '0' && word[i] <= '9'))) ++i;
    return i && i < length && word[i] == '=' ? i : 0;
}

/* Words Binit reads, in the order Bash reads them. */
enum word_kind { WORD_ARGUMENT, WORD_VALUE, WORD_OPTION, WORD_ASSIGNMENT, WORD_SUBCOMMAND, WORD_COMMAND };

static void enter_command(struct command_state *, const char *, size_t, struct decoration *, unsigned int);

static enum word_kind next_word(struct command_state *state, const char *word, size_t length, bool plain,
                                struct decoration *extra, unsigned int depth)
{
    // A quoted word never starts with `-`; `--git-dir=$HOME` is still an option.
    bool option = state->options && length > 1 && word[0] == '-';
    if (state->git_value || state->pre_value) {
        state->git_value = state->pre_value = false;
        return WORD_VALUE;
    }
    if (option && text_equals(word, length, "--")) {
        state->options = false;
        return WORD_OPTION;
    }
    if (state->pre) {
        if (option) {
            if (length == 2 && strchr(state->pre->values, word[1])) state->pre_value = true;
            return WORD_OPTION;
        }
        if (state->pre->assignments && plain && assignment_name(word, length)) return WORD_ASSIGNMENT;
        if (state->positionals < state->pre->positionals) {
            ++state->positionals;
            return WORD_ARGUMENT;
        }
        enter_command(state, word, length, extra, depth);
        return WORD_COMMAND;
    }
    if (option) {
        if (state->git)
            state->git_value = text_equals(word, length, "-C") || text_equals(word, length, "-c") ||
                               text_equals(word, length, "--git-dir") || text_equals(word, length, "--work-tree");
        return WORD_OPTION;
    }
    if (state->git) {
        state->git = false;
        return git_subcommand(word, length) ? WORD_SUBCOMMAND : WORD_ARGUMENT;
    }
    return WORD_ARGUMENT;
}

/* Reads the words an alias expands to. Only those after its last separator form the command that the
   typed arguments join; the alias's own name at its start is the command itself, as Bash does not
   expand it again. */
static void alias_words(struct command_state *state, const char *name, size_t name_length, const char *value,
                        struct decoration *extra, unsigned int depth)
{
    const char *start = value;
    char quote = 0;
    for (const char *p = value; *p; ++p) {
        if (quote) {
            if (*p == quote) quote = 0;
            else if (*p == '\\' && quote == '"' && p[1]) ++p;
        } else if (*p == '\\' && p[1]) {
            ++p;
        } else if (*p == '\'' || *p == '"') {
            quote = *p;
        } else if (strchr(";|&\n(", *p)) {
            start = p + 1;
        }
    }
    bool first = true;
    for (const char *p = start; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        const char *word = p;
        quote = 0;
        bool plain = true;
        while (*p && (quote || (*p != ' ' && *p != '\t'))) {
            if (quote) {
                if (*p == quote) quote = 0;
            } else if (*p == '\'' || *p == '"' || *p == '$' || *p == '`') {
                plain = false;
                if (*p != '$' && *p != '`') quote = *p;
            } else if (*p == '\\' && p[1]) {
                ++p;
            }
            ++p;
        }
        size_t length = (size_t)(p - word);
        if (!first) {
            next_word(state, word, length, plain, extra, depth);
        } else if (!assignment_name(word, length)) {
            first = false;
            if (length == name_length && !memcmp(word, name, length))
                enter_command(state, word, length, NULL, depth);
            else
                enter_command(state, word, length, extra, depth);
        }
    }
}

/* Starts reading the command named by a word. An alias is followed into the words it expands to, so
   after alias g='git' the word after `g` is a Git subcommand, and after alias up='sudo pacman -Syu'
   the words after `up` are pacman's arguments. */
static void enter_command(struct command_state *state, const char *word, size_t length,
                          struct decoration *extra, unsigned int depth)
{
    *state = (struct command_state){.options = true};
    const char *value = extra && extra->alias && depth < 8 ? extra->alias(word, length) : NULL;
    if (value) alias_words(state, word, length, value, extra, depth + 1);
    else if (text_equals(word, length, "git")) state->git = true;
    else state->pre = find_precommand(word, length);
}

static bool is_path(TSNode node)
{
    const char *type = ts_node_type(node);
    if (!same(type, "word") && !same(type, "raw_string") && !same(type, "string")) return false;
    if (same(type, "string") && ts_node_named_child_count(node) > 1) return false;
    return ts_node_start_byte(node) < ts_node_end_byte(node);
}

/* An argument is looked up as a path; the one being typed also counts while it begins an existing name. */
static void argument_token(struct decoration *extra, TSNode node)
{
    if (!is_path(node)) return;
    bool typing = extra->cursor == ts_node_end_byte(node);
    token(extra, node, typing ? HL_PARTIAL_NAME : HL_ARGUMENT_NAME);
}

static bool decorate_argument(TSNode child, const char *line, uint8_t *colors, uint32_t length,
                              struct decoration *extra, struct command_state *state)
{
    uint32_t at = ts_node_start_byte(child), end = ts_node_end_byte(child);
    if (at >= end || end > length) return false;
    switch (next_word(state, line + at, end - at, same(ts_node_type(child), "word"), extra, 0)) {
        case WORD_OPTION:
            range(child, HL_OPTION, colors, length);
            return true;
        case WORD_SUBCOMMAND:
            range(child, HL_GIT, colors, length);
            return true;
        case WORD_ASSIGNMENT:
            memset(colors + at, HL_VARIABLE, assignment_name(line + at, end - at));
            return true;
        case WORD_COMMAND:
            range(child, HL_COMMAND, colors, length);
            token(extra, child, HL_COMMAND_NAME);
            return same(ts_node_type(child), "word");
        case WORD_VALUE:
        case WORD_ARGUMENT:
            break;
    }
    argument_token(extra, child);
    return false;
}

/* How a redirection uses its target: a file it reads, a file it writes, or another descriptor. */
enum redirect_kind { REDIRECT_OUTPUT, REDIRECT_INPUT, REDIRECT_DUPLICATE };

static enum redirect_kind redirect_kind(const char *operator)
{
    if (same(operator, "<") || same(operator, "<>")) return REDIRECT_INPUT;
    if (same(operator, ">&") || same(operator, "<&")) return REDIRECT_DUPLICATE;
    return REDIRECT_OUTPUT;
}

static int command_position(TSNode error, uint32_t index)
{
    if (!index) return 1;
    const char *before = ts_node_type(ts_node_child(error, index - 1));
    const char *starts[] = {"then", "do", "else", "elif", "if", "while", "until", ";", "|", "|&", "&&", "||", "&", "{", "(", "$("};
    for (size_t i = 0; i < sizeof(starts) / sizeof(*starts); ++i)
        if (!strcmp(before, starts[i])) return 1;
    return 0;
}

/* A quote without a later partner in the same ERROR is unterminated: the string runs to the ERROR end.
 * An unterminated single quote comes as a childless ERROR that starts with it. */
static void paint_unterminated_quote(TSNode error, const char *line, uint8_t *colors, uint32_t length)
{
    uint32_t count = ts_node_child_count(error), end = ts_node_end_byte(error);
    if (!count && end > ts_node_start_byte(error) && end <= length && line[ts_node_start_byte(error)] == '\'')
        memset(colors + ts_node_start_byte(error), 2, end - ts_node_start_byte(error));
    for (uint32_t i = 0; i < count; ++i) {
        const char *type = ts_node_type(ts_node_child(error, i));
        if (strcmp(type, "\"") != 0 && strcmp(type, "'") != 0) continue;
        uint32_t j = i + 1;
        while (j < count && strcmp(ts_node_type(ts_node_child(error, j)), type) != 0) ++j;
        if (j < count) {i = j; continue;}
        uint32_t start = ts_node_start_byte(ts_node_child(error, i));
        if (start <= end && end <= length) memset(colors + start, 2, end - start);
        return;
    }
}

static void paint(TSNode node, const char *line, uint8_t *colors, uint32_t length,
                  unsigned int depth, struct decoration *extra)
{
    if (depth > 128 || ts_node_is_missing(node)) return;
    int error = ts_node_is_error(node);
    const char *type = ts_node_type(node);
    uint32_t count = ts_node_child_count(node);
    bool command = extra && same(type, "command"), redirect = extra && same(type, "file_redirect");
    bool function = extra && same(type, "function_definition"), test = same(type, "test_command");
    bool operand = extra && (same(type, "unary_expression") || same(type, "binary_expression"));
    struct command_state state = {.options = true};
    enum redirect_kind target = REDIRECT_OUTPUT;
    const char *operator = "";
    if (error) paint_unterminated_quote(node, line, colors, length);
    else {
        uint8_t color = node_color(type);
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        if (same(type, "heredoc_body") && end > start && end <= length && line[end - 1] == '\n') --end;
        if (extra) {
            if (same(type, "expansion") || same(type, "simple_expansion")) color = HL_EXPANSION;
            if (same(type, "file_descriptor")) color = HL_REDIRECTION;
            if (count == 0) delimiters(extra, node);
            if (color == HL_COMMAND) token(extra, node, HL_COMMAND_NAME);
        }
        if (color && start <= end && end <= length) memset(colors + start, color, end - start);
    }
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        const char *child_type = ts_node_type(child);
        bool named = ts_node_is_named(child);
        if (error && !strcmp(child_type, "word") && command_position(node, i)) {
            range(child, HL_COMMAND, colors, length);
            if (extra) token(extra, child, HL_COMMAND_NAME);
        }
        // `[[`, `]]` are reserved words; `[` and `]` belong to the test builtin.
        if (test && !named)
            range(child, same(child_type, "[[") || same(child_type, "]]") ? HL_KEYWORD : HL_COMMAND, colors, length);
        if (extra) {
            const char *field = (command || redirect || function) ? ts_node_field_name_for_child(node, i) : NULL;
            if (command && field && same(field, "name")) {
                uint32_t at = ts_node_start_byte(child), end = ts_node_end_byte(child);
                if (at < end && end <= length) enter_command(&state, line + at, end - at, extra, 0);
            }
            if (command && field && same(field, "argument") &&
                decorate_argument(child, line, colors, length, extra, &state)) continue;
            if (redirect && !named && !same(child_type, "file_descriptor")) {
                operator = child_type;
                target = redirect_kind(operator);
            }
            if (redirect && field && same(field, "destination")) {
                if (target == REDIRECT_DUPLICATE && (same(child_type, "number") || word_equals(child, line, "-")))
                    range(child, HL_REDIRECTION, colors, length);
                else if (is_path(child))
                    token(extra, child, target == REDIRECT_INPUT || same(operator, "<&") ? HL_PATH_NAME : HL_OUTPUT_NAME);
            }
            if (function && field && same(field, "name")) range(child, HL_FUNCTION, colors, length);
            if (operand && same(child_type, "test_operator")) range(child, HL_OPTION, colors, length);
            if (operand && same(child_type, "word")) argument_token(extra, child);
            if ((redirect || same(type, "heredoc_redirect") || same(type, "herestring_redirect")) && !named)
                range(child, HL_REDIRECTION, colors, length);
            if (error && (same(child_type, "<<") || same(child_type, "<<-") || same(child_type, "<<<")))
                range(child, HL_REDIRECTION, colors, length);
            if ((same(type, "command_substitution") || same(type, "process_substitution") ||
                 same(type, "arithmetic_expansion")) && !named)
                range(child, HL_SUBSTITUTION, colors, length);
            if (same(type, "compound_statement") && (same(child_type, "((") || same(child_type, "))")))
                range(child, HL_KEYWORD, colors, length);
        }
        paint(child, line, colors, length, depth + 1, extra);
    }
}

static int parse(const char *line, size_t length)
{
    if (length > BINIT_HIGHLIGHT_LIMIT) return 0;
    if (!parser) {
        parser = ts_parser_new();
        if (!parser || !ts_parser_set_language(parser, tree_sitter_bash())) {binit_highlight_clear(); return 0;}
    }
    uint32_t size = (uint32_t)length, start = 0, suffix = 0;
    if (previous) {
        while (start < previous_length && start < size && previous_line[start] == line[start]) ++start;
        if (start == previous_length && start == size) return 1;
        while (suffix < previous_length - start && suffix < size - start && previous_line[previous_length-suffix-1] == line[size-suffix-1]) ++suffix;
        TSInputEdit edit = {start, previous_length-suffix, size-suffix, point_at(previous_line, start),
                            point_at(previous_line, previous_length-suffix), point_at(line, size-suffix)};
        ts_tree_edit(previous, &edit);
    }
    TSTree *tree = ts_parser_parse_string(parser, previous, line, size);
    if (!tree) {binit_highlight_clear(); return 0;}
    char *copy = malloc(length + 1);
    if (!copy) {ts_tree_delete(tree); binit_highlight_clear(); return 0;}
    memcpy(copy, line, length);
    copy[length] = '\0';
    if (previous) ts_tree_delete(previous);
    free(previous_line);
    previous = tree;
    previous_line = copy;
    previous_length = size;
    return 1;
}

int binit_highlight(const char *line, size_t length, uint8_t *colors)
{
    if (!parse(line, length)) return 0;
    memset(colors, 0, length);
    paint(ts_tree_root_node(previous), line, colors, (uint32_t)length, 0, NULL);
    return 1;
}

/* Mark only a second pipeline operator in a simple, unquoted command.
   Bash accepts a trailing pipe while a line is being entered, so it is left alone. */
void binit_highlight_errors(const char *line, size_t length, uint8_t *colors)
{
    if (!previous || previous_length != length || memcmp(previous_line, line, length) != 0 ||
        !ts_node_has_error(ts_tree_root_node(previous))) return;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)line[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' ||
              c == '/' || c == ' ' || c == '\t' || c == '|')) return;
    }
    for (size_t i = 0; i < length; ++i) {
        if (line[i] != '|') continue;
        size_t next = i + 1;
        if (next < length && line[next] == '|') ++next;
        while (next < length && (line[next] == ' ' || line[next] == '\t')) ++next;
        if (next < length && line[next] == '|') colors[next] = HL_SYNTAX_ERROR;
        i = next ? next - 1 : next;
    }
}

int binit_highlight_extended(const char *line, size_t length, size_t cursor, uint8_t *colors,
                            struct binit_highlight_tokens *tokens, binit_highlight_alias_fn alias)
{
    tokens->count = 0;
    if (!parse(line, length)) return 0;
    struct decoration extra = {.tokens = tokens, .alias = alias, .cursor = cursor, .depth = 0, .overflow = 0,
                               .opening = {0}, .closing = {0}};
    memset(colors, 0, length);
    paint(ts_tree_root_node(previous), line, colors, (uint32_t)length, 0, &extra);
    memset(colors + extra.opening.start, HL_BRACKET, extra.opening.width);
    memset(colors + extra.closing.start, HL_BRACKET, extra.closing.width);
    return 1;
}

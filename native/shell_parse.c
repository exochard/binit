#include "shell_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct binit_precommand precommands[] = {
    {"builtin", "", 0, false},
    {"chronic", "", 0, false},
    {"command", "", 0, false},
    {"doas", "uC", 0, false},
    {"eatmydata", "", 0, false},
    {"env", "CPSu", 0, true},
    {"exec", "a", 0, false},
    {"flock", "wE", 1, false},
    {"ionice", "cnp", 0, false},
    {"nice", "n", 0, false},
    {"nohup", "", 0, false},
    {"pkexec", "u", 0, false},
    {"setsid", "", 0, false},
    {"stdbuf", "eio", 0, false},
    {"sudo", "CDghprRtTuU", 0, true},
    {"taskset", "", 1, false},
    {"time", "", 0, false},
    {"timeout", "ks", 1, false},
    {"unbuffer", "", 0, false},
    {"watch", "n", 0, false},
    {"xargs", "adEILnPs", 0, false},
};

static bool text_equals(const char *text, size_t length, const char *word)
{
    return strlen(word) == length && memcmp(text, word, length) == 0;
}

const struct binit_precommand *binit_find_precommand(const char *word, size_t length)
{
    for (size_t i = 0; i < sizeof precommands / sizeof *precommands; ++i)
        if (text_equals(word, length, precommands[i].name)) return &precommands[i];
    return NULL;
}

bool binit_lookup_precommand(const char *word, size_t length, const char *extra_list,
                             struct binit_precommand *out)
{
    const struct binit_precommand *found = binit_find_precommand(word, length);
    if (found) {
        if (out) *out = *found;
        return true;
    }
    if (!extra_list || !*extra_list || !length) return false;
    for (const char *p = extra_list; *p;) {
        size_t span = strcspn(p, ",: \t");
        if (span == length && memcmp(p, word, length) == 0) {
            if (out) *out = (struct binit_precommand){.name = "", .values = "", .positionals = 0, .assignments = false};
            return true;
        }
        p += span;
        while (*p && strchr(",: \t", *p)) ++p;
    }
    return false;
}

size_t binit_assignment_name(const char *word, size_t length)
{
    size_t i = 0;
    while (i < length && (word[i] == '_' || (word[i] >= 'a' && word[i] <= 'z') ||
                          (word[i] >= 'A' && word[i] <= 'Z') || (i && word[i] >= '0' && word[i] <= '9')))
        ++i;
    return i && i < length && word[i] == '=' ? i : 0;
}

bool binit_is_command_opener(const char *word, size_t length)
{
    static const char *const openers[] = {
        "!", "coproc", "do", "elif", "else", "if", "then", "time", "until", "while", "{"
    };
    for (size_t i = 0; i < sizeof openers / sizeof *openers; ++i)
        if (text_equals(word, length, openers[i])) return true;
    return false;
}

bool binit_unescape_literal(const char *start, const char *end, char *out, size_t capacity, bool *quoted)
{
    if (!start || !end || start >= end || !out || !capacity) return false;
    char quote = (*start == '\'' || *start == '"') ? *start++ : '\0';
    bool is_quoted = quote != '\0';
    if (quote && (start == end || *--end != quote)) return false;
    if (start == end || (quote && *start == '~')) return false;
    if (*start == '~' && start + 1 < end && start[1] != '/') return false;
    if (*start == '~' && start + 1 == end) return false;
    size_t used = 0;
    for (const char *p = start; p < end; ++p) {
        if (quote == '"' && strchr("$\"\\`", *p)) return false;
        if (quote == '\'' && *p == '\'') return false;
        if (!quote && *p == '\\' && p + 1 < end) {
            is_quoted = true;
            ++p;
        } else if (!quote && strchr(" \t\r\n'\"`\\$*?[]{}<>()|&;!", *p)) {
            return false;
        }
        if (used + 1 >= capacity) return false;
        out[used++] = *p;
    }
    out[used] = '\0';
    if (quoted) *quoted = is_quoted;
    return !(is_quoted && out[0] == '~');
}

bool binit_alias_reshapes_str(const char *name, const char *value, binit_alias_lookup_fn alias_fn)
{
    static const char *const openers[] = {
        "!", "[[", "case", "coproc", "do", "elif", "else", "for",
        "function", "if", "in", "select", "then", "time", "until", "while", "{"
    };
    const char *current_name = name;
    const char *current_value = value;
    for (int depth = 0; current_value && depth < 8; ++depth) {
        size_t length = strlen(current_value), segment = 0;
        while (length && strchr(" \t\n", current_value[length - 1])) --length;
        if (!length) return true;
        char quote = 0;
        for (size_t i = 0; i < length; ++i) {
            if (quote) {
                if (current_value[i] == quote) quote = 0;
                else if (current_value[i] == '\\' && quote == '"' && i + 1 < length) ++i;
            } else if (current_value[i] == '\\' && i + 1 < length) {
                ++i;
            } else if (current_value[i] == '\'' || current_value[i] == '"') {
                quote = current_value[i];
            } else if (strchr(";|&\n(", current_value[i])) {
                segment = i + 1;
            }
        }
        if (quote || strchr("|&;({\\", current_value[length - 1])) return true;
        size_t start = length;
        while (start > segment && !strchr(" \t", current_value[start - 1])) --start;
        for (size_t i = 0; i < sizeof openers / sizeof *openers; ++i)
            if (text_equals(current_value + start, length - start, openers[i])) return true;
        while (segment < length && strchr(" \t", current_value[segment])) ++segment;
        size_t head = strcspn(current_value + segment, " \t");
        if (!head || head >= 256 || !alias_fn) return false;
        if (current_name && text_equals(current_value + segment, head, current_name)) return false;
        const char *next = alias_fn(current_value + segment, head);
        if (!next) return false;
        static char next_name[257];
        memcpy(next_name, current_value + segment, head);
        next_name[head] = '\0';
        current_name = next_name;
        current_value = next;
    }
    return true;
}

struct raw_token {
    char text[96];
    size_t start, end;
    bool quoted;
    bool has_expansion;
    bool is_redirect_target;
    bool literal; /* do not re-expand as alias */
};

static bool safe_command_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '+' || c == '-';
}

static bool tokenize_slice(const char *text, size_t start_offset, size_t end_offset,
                           struct raw_token *tokens, size_t *count, size_t max_tokens,
                           bool *out_in_quote, char *out_quote_char,
                           bool *out_in_arith, bool *out_after_redirect)
{
    size_t i = start_offset;
    bool expect_redirect_target = false;
    int arith_depth = 0;
    *count = 0;
    *out_in_quote = false;
    *out_quote_char = '\0';
    *out_in_arith = false;
    *out_after_redirect = false;

    while (i < end_offset) {
        if (arith_depth > 0) {
            if (text[i] == '(' && i + 1 < end_offset && text[i + 1] == '(') {
                ++arith_depth;
                i += 2;
                continue;
            }
            if (text[i] == ')' && i + 1 < end_offset && text[i + 1] == ')') {
                --arith_depth;
                i += 2;
                continue;
            }
            ++i;
            continue;
        }
        while (i < end_offset && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i >= end_offset) break;

        /* Comments run to newline. */
        if (text[i] == '#') {
            while (i < end_offset && text[i] != '\n') ++i;
            continue;
        }

        /* Command separators reset the active simple command. */
        if (text[i] == '\n' || text[i] == ';' || text[i] == '|') {
            *count = 0;
            expect_redirect_target = false;
            if (i + 1 < end_offset && ((text[i] == '|' && (text[i + 1] == '|' || text[i + 1] == '&')) ||
                                       (text[i] == ';' && (text[i + 1] == ';' || text[i + 1] == '&'))))
                i += 2;
            else
                ++i;
            continue;
        }
        if (text[i] == '&') {
            if (i + 1 < end_offset && text[i + 1] == '>') {
                expect_redirect_target = true;
                i += (i + 2 < end_offset && text[i + 2] == '>') ? 3 : 2;
                continue;
            }
            *count = 0;
            expect_redirect_target = false;
            i += (i + 1 < end_offset && text[i + 1] == '&') ? 2 : 1;
            continue;
        }
        if (text[i] == '(') {
            if (i + 1 < end_offset && text[i + 1] == '(') {
                ++arith_depth;
                *count = 0;
                expect_redirect_target = false;
                i += 2;
                continue;
            }
            *count = 0;
            expect_redirect_target = false;
            ++i;
            continue;
        }
        if (text[i] == ')') {
            *count = 0;
            expect_redirect_target = false;
            ++i;
            continue;
        }
        if (text[i] == '$' && i + 1 < end_offset && text[i + 1] == '(') {
            if (i + 2 < end_offset && text[i + 2] == '(') {
                ++arith_depth;
                i += 3;
                continue;
            }
            *count = 0;
            expect_redirect_target = false;
            i += 2;
            continue;
        }
        if (text[i] == '<' || text[i] == '>') {
            char op = text[i];
            if (i + 1 < end_offset && text[i + 1] == '(') {
                /* Process substitution `<(` / `>(` starts an inner command. */
                *count = 0;
                expect_redirect_target = false;
                i += 2;
                continue;
            }
            expect_redirect_target = true;
            ++i;
            if (i < end_offset && (text[i] == op || text[i] == '&' || text[i] == '|' ||
                                   (op == '<' && text[i] == '>'))) {
                char second = text[i++];
                if (op == '<' && second == '<' && i < end_offset && (text[i] == '<' || text[i] == '-'))
                    ++i;
            }
            continue;
        }

        /* Read one shell word. */
        size_t word_start = i;
        char quote = '\0';
        bool quoted = false;
        bool has_expansion = false;
        char buf[96];
        size_t used = 0;
        bool overflow = false;

        while (i < end_offset) {
            char c = text[i];
            if (quote == '\'') {
                if (c == '\'') {
                    quote = '\0';
                    ++i;
                    continue;
                }
                if (used + 1 < sizeof buf) buf[used++] = c;
                else overflow = true;
                ++i;
                continue;
            }
            if (quote == '"') {
                if (c == '"') {
                    quote = '\0';
                    ++i;
                    continue;
                }
                if (c == '\\' && i + 1 < end_offset) {
                    char next = text[i + 1];
                    if (next == '$' || next == '`' || next == '"' || next == '\\' || next == '\n') {
                        ++i;
                        c = next;
                    }
                } else if (c == '$' || c == '`') {
                    has_expansion = true;
                }
                if (used + 1 < sizeof buf) buf[used++] = c;
                else overflow = true;
                ++i;
                continue;
            }
            /* Unquoted */
            if (c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '|' || c == '&' ||
                c == '(' || c == ')' || c == '<' || c == '>')
                break;
            if (c == '\\') {
                quoted = true;
                if (i + 1 < end_offset) {
                    ++i;
                    if (used + 1 < sizeof buf) buf[used++] = text[i];
                    else overflow = true;
                }
                ++i;
                continue;
            }
            if (c == '\'' || c == '"') {
                quoted = true;
                quote = c;
                ++i;
                continue;
            }
            if (c == '$' && i + 1 < end_offset && text[i + 1] == '\'') {
                quoted = true;
                i += 2;
                while (i < end_offset && text[i] != '\'') {
                    if (text[i] == '\\' && i + 1 < end_offset) ++i;
                    if (used + 1 < sizeof buf) buf[used++] = text[i];
                    else overflow = true;
                    ++i;
                }
                if (i < end_offset) ++i;
                else {
                    quote = '\'';
                }
                continue;
            }
            if (c == '$' && i + 1 < end_offset && text[i + 1] == '(') {
                /* Embedded $(...) or $((...)): break out to handle nested command/arith if cursor is inside. */
                if (i + 2 < end_offset && text[i + 2] == '(') {
                    ++arith_depth;
                    i += 3;
                    break;
                }
                *count = 0;
                expect_redirect_target = false;
                i += 2;
                break;
            }
            if (c == '$' || c == '`') has_expansion = true;
            if (used + 1 < sizeof buf) buf[used++] = c;
            else overflow = true;
            ++i;
        }

        /* Numeric fd prefix directly attached to a redirect operator (e.g. `2>&1`). */
        if (!quoted && !has_expansion && used > 0 && i < end_offset && (text[i] == '<' || text[i] == '>')) {
            bool all_digits = true;
            for (size_t k = 0; k < used; ++k) all_digits &= (buf[k] >= '0' && buf[k] <= '9');
            if (all_digits) continue;
        }

        if (quote != '\0') {
            *out_in_quote = true;
            *out_quote_char = quote;
        }

        if (word_start < i) {
            if (*count < max_tokens) {
                struct raw_token *tok = &tokens[(*count)++];
                tok->start = word_start;
                tok->end = i;
                tok->quoted = quoted;
                tok->has_expansion = has_expansion;
                tok->is_redirect_target = expect_redirect_target;
                tok->literal = false;
                if (overflow) tok->text[0] = '\0';
                else {
                    memcpy(tok->text, buf, used);
                    tok->text[used] = '\0';
                }
            }
            expect_redirect_target = false;
        }
    }

    *out_in_arith = arith_depth > 0;
    *out_after_redirect = expect_redirect_target;
    return true;
}

static bool expand_alias_into_tokens(struct raw_token *tokens, size_t *count, size_t max_tokens,
                                     size_t at, const char *alias_name, const char *alias_value)
{
    struct raw_token spliced[BINIT_MAX_COMMAND_WORDS];
    size_t used = 0;
    bool in_quote = false, in_arith = false, after_redir = false;
    char qchar = '\0';
    size_t vlen = strlen(alias_value);
    tokenize_slice(alias_value, 0, vlen, spliced, &used, BINIT_MAX_COMMAND_WORDS,
                   &in_quote, &qchar, &in_arith, &after_redir);
    if (in_quote || in_arith || after_redir || used == 0) return false;
    if (*count - 1u + used > max_tokens) return false;
    for (size_t i = 0; i < used; ++i) {
        if (i == 0 && strcmp(spliced[0].text, alias_name) == 0) spliced[0].literal = true;
    }
    memmove(&tokens[at + used], &tokens[at + 1], (*count - at - 1u) * sizeof tokens[0]);
    memcpy(&tokens[at], spliced, used * sizeof tokens[0]);
    *count += used - 1u;
    return true;
}

bool binit_analyze_command(const char *line, size_t length, size_t point,
                           binit_alias_lookup_fn alias_fn, const char *extra_precommands,
                           struct binit_command_context *out)
{
    if (!line || !out) return false;
    memset(out, 0, sizeof *out);
    if (point > length) point = length;
    out->word_start = point;
    out->word_end = point;

    struct raw_token tokens[BINIT_MAX_COMMAND_WORDS];
    size_t count = 0;
    bool in_quote = false, in_arith = false, after_redirect = false;
    char quote_char = '\0';
    tokenize_slice(line, 0, point, tokens, &count, BINIT_MAX_COMMAND_WORDS,
                   &in_quote, &quote_char, &in_arith, &after_redirect);

    out->in_quote = in_quote;
    out->quote_char = quote_char;
    out->in_arithmetic = in_arith;
    out->after_redirect = after_redirect;

    if (in_arith) return true;

    /* Determine whether the last token ends right at `point` (is the current word). */
    bool has_current_word = count > 0 && tokens[count - 1].end == point;
    size_t prefix_count = has_current_word ? count - 1 : count;
    if (has_current_word) {
        out->word_start = tokens[count - 1].start;
        out->word_end = tokens[count - 1].end;
        out->word_quoted = tokens[count - 1].quoted;
        out->word_has_expansion = tokens[count - 1].has_expansion;
        if (tokens[count - 1].is_redirect_target) {
            out->after_redirect = true;
        }
    }

    /* Filter out redirection target tokens from prefix when walking command words. */
    struct raw_token words[BINIT_MAX_COMMAND_WORDS];
    size_t wcount = 0;
    for (size_t i = 0; i < prefix_count; ++i) {
        if (!tokens[i].is_redirect_target) words[wcount++] = tokens[i];
    }

    struct binit_precommand pre = {0};
    bool in_pre = false;
    bool pre_value = false;
    unsigned char pre_pos = 0;
    size_t at = 0;
    int expansions = 0;

    while (at < wcount) {
        const struct raw_token *tok = &words[at];
        const char *w = tok->text;
        size_t wlen = strlen(w);

        if (in_pre) {
            if (pre_value) {
                pre_value = false;
                ++at;
                continue;
            }
            if (wlen > 1 && w[0] == '-' && !tok->quoted) {
                if (wlen == 2 && w[1] == '-') {
                    in_pre = false;
                    ++at;
                    continue;
                }
                if (wlen == 2 && strchr(pre.values, w[1])) pre_value = true;
                ++at;
                continue;
            }
            if (pre.assignments && !tok->quoted && binit_assignment_name(w, wlen)) {
                ++at;
                continue;
            }
            if (pre_pos < pre.positionals) {
                ++pre_pos;
                ++at;
                continue;
            }
            in_pre = false;
            /* Fall through to examine this word as the wrapped command. */
        }

        if (!tok->quoted && binit_assignment_name(w, wlen)) {
            ++at;
            continue;
        }
        if (!tok->quoted && binit_is_command_opener(w, wlen)) {
            if (text_equals(w, wlen, "time")) {
                in_pre = true;
                pre = (struct binit_precommand){"time", "", 0, false};
                pre_value = false;
                pre_pos = 0;
            }
            ++at;
            continue;
        }
        if (!tok->quoted && binit_lookup_precommand(w, wlen, extra_precommands, &pre)) {
            in_pre = true;
            pre_value = false;
            pre_pos = 0;
            ++at;
            continue;
        }
        if (!tok->quoted && !tok->literal && alias_fn && expansions < 6 && wlen > 0) {
            const char *val = alias_fn(w, wlen);
            if (val) {
                if (expand_alias_into_tokens(words, &wcount, BINIT_MAX_COMMAND_WORDS, at, w, val)) {
                    ++expansions;
                    continue;
                }
                /* An alias that ends with a separator or opener leaves the next word in command position. */
                if (binit_alias_reshapes_str(w, val, alias_fn)) {
                    out->command_position = !out->after_redirect;
                    return true;
                }
            }
        }
        break;
    }

    if (at >= wcount) {
        /* If we're still inside a precommand expecting an option value or positional operand,
           the word at point is NOT yet in command position. */
        if (in_pre && (pre_value || pre_pos < pre.positionals)) {
            out->command_position = false;
        } else {
            out->command_position = !out->after_redirect;
        }
        return true;
    }

    /* Found the effective command word at words[at]. */
    out->command_position = false;
    const char *cmd = words[at].text;
    const char *base = strrchr(cmd, '/');
    base = base ? base + 1 : cmd;
    bool valid_base = *base != '\0' && *base != '-';
    for (const char *p = base; valid_base && *p; ++p) valid_base = safe_command_char(*p);
    if (valid_base) snprintf(out->command, sizeof out->command, "%s", base);

    bool options_active = true;
    for (size_t i = at + 1; i < wcount; ++i) {
        const char *arg = words[i].text;
        if (options_active && strcmp(arg, "--") == 0 && !words[i].quoted) {
            options_active = false;
            out->after_double_dash = true;
            continue;
        }
        if (options_active && arg[0] == '-' && !words[i].quoted) continue;
        if (out->arg_count < 2)
            snprintf(out->first_args[out->arg_count], sizeof out->first_args[0], "%s", arg);
        ++out->arg_count;
    }
    return true;
}

size_t binit_split_words(const char *line, size_t length, char *buf, size_t buf_size,
                         const char **words, size_t max_words, bool *trailing_space)
{
    if (trailing_space) *trailing_space = false;
    if (!line || !buf || !buf_size || !words || !max_words) return 0;
    size_t count = 0, used = 0, i = 0;
    while (i < length && count < max_words) {
        while (i < length && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= length) {
            if (trailing_space && count > 0) *trailing_space = true;
            break;
        }
        size_t start = used;
        char quote = '\0';
        while (i < length) {
            char c = line[i];
            if (quote == '\'') {
                if (c == '\'') {quote = '\0'; ++i; continue;}
            } else if (quote == '"') {
                if (c == '"') {quote = '\0'; ++i; continue;}
                if (c == '\\' && i + 1 < length && strchr("$\"`\\\n", line[i + 1])) c = line[++i];
            } else {
                if (c == ' ' || c == '\t') break;
                if (c == '\'' || c == '"') {quote = c; ++i; continue;}
                if (c == '\\' && i + 1 < length) c = line[++i];
            }
            if (used + 1 >= buf_size) return 0;
            buf[used++] = c;
            ++i;
        }
        if (used >= buf_size) return 0;
        buf[used++] = '\0';
        words[count++] = buf + start;
        if (i < length && (line[i] == ' ' || line[i] == '\t')) {
            size_t j = i;
            while (j < length && (line[j] == ' ' || line[j] == '\t')) ++j;
            if (j == length && trailing_space) *trailing_space = true;
        }
    }
    return count;
}

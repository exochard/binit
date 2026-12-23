#include "editor_internal.h"

/* Space and Enter in emacs-standard, vi-insert and vi-command while abbreviations are on. */
static struct binit_binding abbreviation_keys[3][3];
static bool abbreviations_enabled;

bool binit_ed_abbreviations_enabled(void)
{
    return abbreviations_enabled;
}

static const char *lookup_assoc(const char *var_name, const char *key)
{
    if (!abbreviations_enabled || !*key) return NULL;
    SHELL_VAR *table = find_variable(var_name);
    if (!table || !assoc_p(table) || invisible_p(table)) return NULL;
    const char *value = assoc_reference(assoc_cell(table), (char *)key);
    return value && *value ? value : NULL;
}

/* The expansion of an abbreviation in the BINIT_ABBREVIATIONS associative array, or NULL. */
const char *binit_ed_abbreviation_value(const char *name)
{
    return lookup_assoc("BINIT_ABBREVIATIONS", name);
}

/* Replaces the word ending at `end` with its abbreviation, as fish does: `gco` becomes
   `git checkout`, anywhere entries in BINIT_ABBREVIATIONS_ANYWHERE expand in argument position
   (e.g. `L` -> `| less`). When BINIT_ABBREVIATION_CURSOR names a token, that token positions
   rl_point and a doubled one is literal; unset, every expansion is inserted as written, so
   `date +%F` keeps its format. */
static bool expand_abbreviation(int end, bool *placed_cursor)
{
    if (placed_cursor) *placed_cursor = false;
    const char *line = rl_line_buffer;
    if (!line || end < 1 || end > rl_end || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1) return false;
    struct binit_command_context cmd;
    if (!binit_analyze_command(line, (size_t)rl_end, (size_t)end,
                               binit_ed_alias_lookup, binit_ed_extra_precommands(), &cmd))
        return false;
    if (cmd.in_quote || cmd.in_arithmetic || cmd.word_quoted || cmd.word_has_expansion ||
        cmd.word_start >= (size_t)end)
        return false;
    size_t begin = cmd.word_start, length = (size_t)end - begin;
    if (!length || length > 64) return false;
    for (size_t i = begin; i < (size_t)end; ++i)
        if (strchr(" \t\n;|&()<>'\"`$\\{}=", line[i])) return false;
    char word[65];
    memcpy(word, line + begin, length);
    word[length] = '\0';
    const char *value = cmd.command_position ? binit_ed_abbreviation_value(word) : NULL;
    if (!value) value = lookup_assoc("BINIT_ABBREVIATIONS_ANYWHERE", word);
    if (!value) return false;

    const char *cursor_tok = get_string_value("BINIT_ABBREVIATION_CURSOR");
    if (!cursor_tok) cursor_tok = "";
    size_t tok_len = strlen(cursor_tok);

    char expanded[4097];
    size_t out_len = 0, cursor_offset = 0;
    bool has_cursor = false;
    /* An expansion cut short could still run on Enter, so one that does not fit is not made. */
    if (strlen(value) >= sizeof expanded) return false;
    for (const char *p = value; *p;) {
        if (tok_len > 0 && strncmp(p, cursor_tok, tok_len) == 0) {
            if (strncmp(p + tok_len, cursor_tok, tok_len) == 0) {
                memcpy(expanded + out_len, cursor_tok, tok_len);
                out_len += tok_len;
                p += 2u * tok_len;
                continue;
            }
            if (!has_cursor) {
                has_cursor = true;
                cursor_offset = out_len;
                p += tok_len;
                continue;
            }
        }
        expanded[out_len++] = *p++;
    }
    expanded[out_len] = '\0';

    rl_begin_undo_group();
    rl_delete_text((int)begin, end);
    rl_point = (int)begin;
    rl_insert_text(expanded);
    if (has_cursor) rl_point = (int)begin + (int)cursor_offset;
    rl_end_undo_group();
    if (placed_cursor) *placed_cursor = has_cursor;
    return true;
}

static int abbreviation_space(int count, int key)
{
    bool placed_cursor = false;
    if (count == 1 && !rl_explicit_arg && (!rl_line_buffer[rl_point] || strchr(" \t;|&)", rl_line_buffer[rl_point])))
        expand_abbreviation(rl_point, &placed_cursor);
    if (placed_cursor) return 0;
    return rl_insert(count, key);
}

static int abbreviation_accept(int count, int key)
{
    bool placed_cursor = false;
    if (expand_abbreviation(rl_end, &placed_cursor)) rl_redisplay();
    return rl_newline(count, key);
}

int binit_ed_enable_abbreviations(void)
{
    if (abbreviations_enabled) return EXECUTION_SUCCESS;
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    static const char *const names[] = {"emacs-standard", "vi-insert", "vi-command"};
    static const int keys[] = {' ', '\r', '\n'};
    size_t taken = 0;
    for (size_t i = 0; i < 3; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        for (size_t j = 0; map && j < 3; ++j) {
            rl_command_func_t *original = keys[j] == ' ' ? rl_insert : rl_newline;
            if ((i == 2 && keys[j] == ' ') || map[keys[j]].type != ISFUNC || map[keys[j]].function != original) continue;
            binit_ed_bind_key(&abbreviation_keys[i][j], map, keys[j], original,
                              keys[j] == ' ' ? abbreviation_space : abbreviation_accept);
            ++taken;
        }
    }
    if (!taken) {
        builtin_error("abbreviations: the space and return keys have custom bindings");
        return EXECUTION_FAILURE;
    }
    abbreviations_enabled = true;
    return EXECUTION_SUCCESS;
}

void binit_ed_disable_abbreviations(void)
{
    static const int keys[] = {' ', '\r', '\n'};
    for (size_t i = 0; i < 3; ++i)
        for (size_t j = 0; j < 3; ++j)
            binit_ed_unbind_key(&abbreviation_keys[i][j], keys[j],
                                keys[j] == ' ' ? abbreviation_space : abbreviation_accept);
    abbreviations_enabled = false;
}

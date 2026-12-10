#include "editor_internal.h"

/* Space and Enter in emacs-standard, vi-insert and vi-command while abbreviations are on. */
static struct binit_binding abbreviation_keys[3][3];
static bool abbreviations_enabled;

bool binit_ed_abbreviations_enabled(void)
{
    return abbreviations_enabled;
}

/* The expansion of an abbreviation in the BINIT_ABBREVIATIONS associative array, or NULL. */
const char *binit_ed_abbreviation_value(const char *name)
{
    if (!abbreviations_enabled || !*name) return NULL;
    SHELL_VAR *table = find_variable("BINIT_ABBREVIATIONS");
    if (!table || !assoc_p(table) || invisible_p(table)) return NULL;
    const char *value = assoc_reference(assoc_cell(table), (char *)name);
    return value && *value ? value : NULL;
}

/* Replaces the command name that ends at `end` with its abbreviation, as fish does: `gco` becomes
   `git checkout`. Only an unquoted word in command position expands, and one undo restores it. */
static bool expand_abbreviation(int end)
{
    const char *line = rl_line_buffer;
    if (!line || end < 1 || end > rl_end || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1) return false;
    int begin = end;
    while (begin > 0 && !strchr(" \t\n;|&()<>'\"`$\\{}=", line[begin - 1])) --begin;
    if (begin == end || end - begin > 64) return false;
    int before = begin;
    while (before > 0 && (line[before - 1] == ' ' || line[before - 1] == '\t')) --before;
    if (before > 0) {
        char separator = line[before - 1], previous = before > 1 ? line[before - 2] : '\0';
        int escapes = 0;
        while (before - 2 - escapes >= 0 && line[before - 2 - escapes] == '\\') ++escapes;
        if (!strchr(";|&(\n", separator) || escapes % 2 || (separator == '&' && strchr("<>", previous)) ||
            (separator == '(' && previous == '('))
            return false;
    }
    bool single = false, twin = false;
    for (int i = 0; i < begin; ++i) {
        if (line[i] == '\\' && !single) ++i;
        else if (line[i] == '\'' && !twin) single = !single;
        else if (line[i] == '"' && !single) twin = !twin;
    }
    if (single || twin) return false;
    char word[65];
    memcpy(word, line + begin, (size_t)(end - begin));
    word[end - begin] = '\0';
    const char *value = binit_ed_abbreviation_value(word);
    if (!value) return false;
    rl_begin_undo_group();
    rl_delete_text(begin, end);
    rl_point = begin;
    rl_insert_text(value);
    rl_end_undo_group();
    return true;
}

static int abbreviation_space(int count, int key)
{
    if (count == 1 && !rl_explicit_arg && (!rl_line_buffer[rl_point] || strchr(" \t;|&)", rl_line_buffer[rl_point])))
        expand_abbreviation(rl_point);
    return rl_insert(count, key);
}

static int abbreviation_accept(int count, int key)
{
    if (expand_abbreviation(rl_end)) rl_redisplay();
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

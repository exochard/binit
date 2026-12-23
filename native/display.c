#include "editor_internal.h"

static bool highlighting_enabled;
static bool highlighting_poll;
static bool colors_painted, suggestion_visible, history_painted, ghost_on_blank_row;
static int ghost_column;
static bool redisplay_running;

static char entered_lines[4096];
static size_t entered_length;
static bool entered_known;

static uint8_t painted_colors[4096];
static size_t painted_length;
static bool line_snapshot_due;

static const char *layout_problem = "";

static bool notices_held, notice_watch, notice_poll;

struct line_snapshot {
    bool taken, interrupted;
    char line[4097], prompt[1024], ghost[1025], debug_trap[512];
    size_t end, point;
    int level, rows, columns;
    const char *keymap, *layout, *ghost_problem;
    bool colored;
    uint8_t colors[4096];
};
static struct line_snapshot line_snapshots[2];
static size_t line_snapshot_latest;

bool binit_ed_highlighting_enabled(void) { return highlighting_enabled; }
bool binit_ed_highlighting_poll(void) { return highlighting_poll; }
bool binit_ed_notice_poll(void) { return notice_poll; }
bool binit_ed_suggestion_visible(void) { return suggestion_visible; }
void binit_ed_set_suggestion_visible(bool visible) { suggestion_visible = visible; }
bool binit_ed_history_painted(void) { return history_painted; }
void binit_ed_set_history_painted(bool painted) { history_painted = painted; }
const char *binit_ed_layout_problem(void) { return layout_problem; }

#ifdef BINIT_HIGHLIGHT
static bool highlighting_extended, highlighting_errors;
static bool highlight_custom_styles;

static const struct {
    const char *name;
    const char *sgr;
} highlight_styles[HL_COLOR_COUNT] = {
    [HL_PLAIN] = {"plain", "0"},
    [HL_COMMENT] = {"comment", "2;3"},
    [HL_STRING] = {"string", "32"},
    [HL_COMMAND] = {"command", "36"},
    [HL_VARIABLE] = {"variable", "33"},
    [HL_KEYWORD] = {"keyword", "1;35"},
    [HL_ALIAS] = {"alias", "96"},
    [HL_FUNCTION] = {"function", "95"},
    [HL_BUILTIN] = {"builtin", "1;36"},
    [HL_EXTERNAL] = {"external", "36"},
    [HL_MISSING] = {"missing", "31"},
    [HL_PATH] = {"path", "4;32"},
    [HL_MISSING_PATH] = {"missing-path", "4;31"},
    [HL_OPTION] = {"option", "34"},
    [HL_EXPANSION] = {"expansion", "93"},
    [HL_SUBSTITUTION] = {"substitution", "35"},
    [HL_REDIRECTION] = {"redirection", "94"},
    [HL_BRACKET] = {"bracket", "1;33"},
    [HL_SUBCOMMAND] = {"subcommand", "1;34"},
    [HL_SYNTAX_ERROR] = {"syntax-error", "1;31"},
};
static char highlight_overrides[HL_COLOR_COUNT][24];

#define HIGHLIGHT_PATTERN_MAX 16u
struct highlight_pattern {
    char text[64];
    size_t length;
    bool prefix_wildcard;
    char sgr[24];
};
static struct highlight_pattern highlight_patterns[HIGHLIGHT_PATTERN_MAX];
static size_t highlight_pattern_count;

#define HIGHLIGHT_FRAME_LIMIT 16384u
struct highlight_request {
    size_t size, count;
    char frame[HIGHLIGHT_FRAME_LIMIT + 2u];
    char directory[BINIT_HIGHLIGHT_LIMIT + 1u];
};
static struct highlight_request highlight_wanted, highlight_pending, highlight_resolved;
static char highlight_result[BINIT_HIGHLIGHT_TOKENS];
static struct {
    size_t start, length;
    char kind;
    uint8_t color;
    char text[64];
} highlight_shown[BINIT_HIGHLIGHT_TOKENS];
static size_t highlight_shown_count;
static char local_unmatched[256];

static const char *alias_only_lookup(const char *word, size_t length)
{
    char name[257];
    if (!expand_aliases || !length || length >= sizeof name) return NULL;
    memcpy(name, word, length);
    name[length] = '\0';
    const alias_t *alias = find_alias(name);
    return alias ? alias->value : NULL;
}

static bool alias_reshapes(const alias_t *alias)
{
    return alias && binit_alias_reshapes_str(alias->name, alias->value, alias_only_lookup);
}

static bool alias_context_unknown(const char *line)
{
    while (*line == ' ' || *line == '\t') ++line;
    size_t length = 0;
    while (line[length] && !strchr(" \t\n;|&()<>", line[length])) ++length;
    if (!length || length > 256 || !expand_aliases) return false;
    char name[257];
    memcpy(name, line, length);
    name[length] = '\0';
    const alias_t *alias = find_alias(name);
    return alias && alias_reshapes(alias);
}

static bool highlight_same_word(size_t i, const char *name)
{
    size_t length = strlen(name), common = highlight_shown[i].length < length ? highlight_shown[i].length : length;
    if (common > sizeof highlight_shown[i].text - 1u) common = sizeof highlight_shown[i].text - 1u;
    return memcmp(highlight_shown[i].text, name, common) == 0;
}

static bool valid_sgr_slice(const char *value, const char *end)
{
    size_t size = (size_t)(end - value);
    if (!size || size >= 24u || *value == ';' || end[-1] == ';') return false;
    for (const char *ch = value; ch < end; ++ch) {
        if ((*ch < '0' || *ch > '9') && (*ch != ';' || ch[-1] == ';')) return false;
    }
    return true;
}

static bool highlight_options(void)
{
    const char *extended = get_string_value("BINIT_HIGHLIGHT_EXTENDED");
    const char *errors = get_string_value("BINIT_HIGHLIGHT_ERRORS");
    if (extended && *extended && strcmp(extended, "0") != 0 && strcmp(extended, "1") != 0) {
        fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_EXTENDED\n", stderr);
        return false;
    }
    if (errors && *errors && strcmp(errors, "0") != 0 && strcmp(errors, "1") != 0) {
        fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_ERRORS\n", stderr);
        return false;
    }
    char styles[HL_COLOR_COUNT][sizeof highlight_overrides[0]] = {{0}};
    const char *p = get_string_value("BINIT_HIGHLIGHT_STYLES");
    bool custom = p && *p;
    while (p && *p) {
        const char *separator = strchr(p, ',');
        const char *end = separator ? separator : p + strlen(p);
        const char *value = memchr(p, '=', (size_t)(end - p));
        if (!value) goto bad_style;
        size_t color = 0, name_size = (size_t)(value - p);
        if (name_size == 3 && memcmp(p, "git", 3) == 0) {
            color = HL_SUBCOMMAND;
        } else {
            while (color < HL_COLOR_COUNT &&
                   (strlen(highlight_styles[color].name) != name_size ||
                    memcmp(p, highlight_styles[color].name, name_size) != 0)) ++color;
        }
        ++value;
        size_t size = (size_t)(end - value);
        if (color == HL_COLOR_COUNT || styles[color][0] || !valid_sgr_slice(value, end)) goto bad_style;
        memcpy(styles[color], value, size);
        if (separator && !separator[1]) goto bad_style;
        p = separator ? separator + 1 : NULL;
    }
    struct highlight_pattern patterns[HIGHLIGHT_PATTERN_MAX];
    memset(patterns, 0, sizeof patterns);
    size_t pat_count = 0;
    const char *pat = get_string_value("BINIT_HIGHLIGHT_PATTERNS");
    while (pat && *pat) {
        const char *sep = pat + strcspn(pat, ",\n");
        const char *end = sep;
        if (end == pat) {
            if (!*sep) break;
            if (*sep == '\n') { pat = sep + 1; continue; }
            goto bad_patterns;
        }
        const char *eq = memrchr(pat, '=', (size_t)(end - pat));
        if (!eq || eq == pat || pat_count >= HIGHLIGHT_PATTERN_MAX) goto bad_patterns;
        size_t plen = (size_t)(eq - pat);
        if (plen >= sizeof patterns[0].text || !valid_sgr_slice(eq + 1, end)) goto bad_patterns;
        struct highlight_pattern *slot = &patterns[pat_count++];
        if (plen >= 2 && pat[plen - 1] == '*' && pat[plen - 2] == ' ') {
            slot->prefix_wildcard = true;
            --plen;
        }
        memcpy(slot->text, pat, plen);
        slot->text[plen] = '\0';
        slot->length = plen;
        size_t slen = (size_t)(end - (eq + 1));
        memcpy(slot->sgr, eq + 1, slen);
        slot->sgr[slen] = '\0';
        if (*sep == ',' && !sep[1]) goto bad_patterns;
        pat = *sep ? sep + 1 : NULL;
    }
    memcpy(highlight_overrides, styles, sizeof styles);
    memcpy(highlight_patterns, patterns, sizeof patterns);
    highlight_pattern_count = pat_count;
    highlighting_extended = !extended || !*extended || strcmp(extended, "1") == 0;
    highlighting_errors = errors && strcmp(errors, "1") == 0;
    highlight_custom_styles = custom || pat_count > 0;
    return true;
bad_style:
    fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_STYLES\n", stderr);
    return false;
bad_patterns:
    fputs("binit: highlighting: invalid BINIT_HIGHLIGHT_PATTERNS\n", stderr);
    return false;
}

static void set_highlighting_poll(bool on)
{
    highlighting_poll = on;
    binit_ed_set_fast_poll_highlight(on);
}

static void highlight_work_reset(void)
{
    binit_path_worker_close(BINIT_PATH_HIGHLIGHT);
    highlight_wanted.size = highlight_pending.size = highlight_resolved.size = 0;
    highlight_shown_count = 0;
    bool was_poll = highlighting_poll;
    set_highlighting_poll(false);
    if (was_poll) binit_ed_maybe_remove_poll_hook();
}

static bool same_highlight_request(const struct highlight_request *a, const struct highlight_request *b)
{
    return a->size && a->size == b->size && memcmp(a->frame, b->frame, a->size) == 0 &&
           strcmp(a->directory, b->directory) == 0;
}

static bool highlight_field(struct highlight_request *request, char kind, const char *text)
{
    size_t remaining = sizeof request->frame - request->size;
    size_t length = strnlen(text, remaining);
    if (length == remaining || length + 1u + (kind != 0) > remaining) return false;
    if (kind) request->frame[request->size++] = kind;
    memcpy(request->frame + request->size, text, length + 1u);
    request->size += length + 1u;
    return true;
}

static bool highlight_literal(struct binit_highlight_token scope, char *name, bool *quoted)
{
    return binit_unescape_literal(rl_line_buffer + scope.start, rl_line_buffer + scope.end,
                                  name, BINIT_HIGHLIGHT_LIMIT + 1u, quoted);
}

/* A pattern of `*`, `?` and brackets without quotes or expansions, sent as typed. A backslash quotes one
   character. */
static bool highlight_pattern_word(struct binit_highlight_token *scope, char *name)
{
    if (scope->role != HL_ARGUMENT_NAME && scope->role != HL_PARTIAL_NAME && scope->role != HL_PATH_NAME) return false;
    size_t length = (size_t)(scope->end - scope->start);
    memcpy(name, rl_line_buffer + scope->start, length);
    name[length] = '\0';
    bool pattern = false;
    for (const char *p = name; *p; ++p) {
        if (*p == '\\' && p[1] && p[1] != '\n') ++p;
        else if (strchr("*?[", *p)) pattern = true;
        else if (strchr(" \t\r\n'\"`${}<>()|&;!", *p)) return false;
    }
    if (!pattern || (name[0] == '~' && name[1] != '/')) return false;
    scope->role = HL_PATTERN_NAME;
    return true;
}

static uint8_t highlight_command(char *name, bool quoted)
{
    if (!quoted && find_reserved_word(name) >= 0) return HL_KEYWORD;
    if (!quoted && ((expand_aliases && find_alias(name)) || binit_ed_abbreviation_value(name))) return HL_ALIAS;
    if (find_function(name)) return HL_FUNCTION;
    struct builtin *previous_builtin = current_builtin;
    sh_builtin_func_t *builtin = find_shell_builtin(name);
    current_builtin = previous_builtin;
    return builtin ? HL_BUILTIN : HL_COMMAND;
}

static bool local_command_scan(const char *prefix, size_t length, const char **keywords, size_t keyword_count)
{
    for (size_t i = 0; i < keyword_count; ++i)
        if (strncmp(keywords[i], prefix, length) == 0) return true;
    for (int i = 0; i < num_shell_builtins; ++i)
        if (shell_builtins[i].name && (shell_builtins[i].flags & BUILTIN_ENABLED) &&
            strncmp(shell_builtins[i].name, prefix, length) == 0) return true;
    bool found = false;
    alias_t **aliases = expand_aliases ? all_aliases() : NULL;
    for (alias_t **alias = aliases; alias && *alias && !found; ++alias)
        found = strncmp((*alias)->name, prefix, length) == 0;
    free(aliases);
    if (found) return true;
    SHELL_VAR **functions = all_visible_functions();
    for (SHELL_VAR **function = functions; function && *function && !found; ++function)
        found = strncmp((*function)->name, prefix, length) == 0;
    free(functions);
    return found;
}

static bool local_command_begins(const char *prefix)
{
    static const char *keywords[] = {"if", "then", "else", "elif", "fi", "case", "esac", "for", "select", "while",
                                     "until", "do", "done", "function", "time", "coproc"};
    size_t length = strlen(prefix);
    if (!length) return false;
    if (local_unmatched[0] && strncmp(prefix, local_unmatched, strlen(local_unmatched)) == 0) return false;
    bool begins = local_command_scan(prefix, length, keywords, sizeof keywords / sizeof *keywords);
    if (!begins && length < sizeof local_unmatched) memcpy(local_unmatched, prefix, length + 1);
    return begins;
}

/* Bash's pathexp.h is not installed with its headers. */
extern int glob_dot_filenames, glob_ignore_case, glob_star;

static char highlight_kind(enum binit_highlight_role role)
{
    static const char kinds[] = {[HL_COMMAND_NAME] = 'c', [HL_PATH_NAME] = 'p', [HL_ARGUMENT_NAME] = 'a',
                                 [HL_PARTIAL_NAME] = 'q', [HL_OUTPUT_NAME] = 'o', [HL_SUBCOMMAND_NAME] = 's'};
    /* The digit tells the daemon which shell options change what a pattern matches. */
    if (role == HL_PATTERN_NAME)
        return (char)('0' + (glob_dot_filenames ? 1 : 0) + (glob_ignore_case ? 2 : 0) + (glob_star ? 4 : 0));
    return kinds[role];
}

static uint8_t highlight_path_color(char kind, char result)
{
    switch (result) {
        case 'e': return HL_EXTERNAL;
        case 'm': return HL_MISSING;
        case 'r': return kind == 'b' ? HL_COMMAND : HL_PATH;
        case 'p': return HL_PATH;
        case 's': return HL_SUBCOMMAND;
        case 'n': return kind == 'p' || kind == 'o' ? HL_MISSING_PATH : HL_PLAIN;
        default: return HL_PLAIN;
    }
}

static void highlight_live(uint8_t *colors, const struct binit_highlight_tokens *tokens)
{
    struct highlight_request *request = &highlight_wanted;
    const char *directory = get_string_value("PWD"), *path = get_string_value("PATH"),
               *home = get_string_value("HOME");
    bool usable = directory && strnlen(directory, sizeof request->directory) < sizeof request->directory;
    struct binit_highlight_token pending[BINIT_HIGHLIGHT_TOKENS];
    char kinds[BINIT_HIGHLIGHT_TOKENS];
    const char *names[BINIT_HIGHLIGHT_TOKENS];
    request->count = 0;
    request->size = 2;
    if (!usable || !highlight_field(request, 0, path ? "1" : "0") ||
        !highlight_field(request, 0, path ? path : "") ||
        !highlight_field(request, 0, home ? home : "")) usable = false;
    for (size_t i = 0; i < tokens->count; ++i) {
        struct binit_highlight_token scope = tokens->items[i];
        char name[BINIT_HIGHLIGHT_LIMIT + 1u];
        bool quoted;
        if (!highlight_literal(scope, name, &quoted) && !highlight_pattern_word(&scope, name)) continue;
        bool command = scope.role == HL_COMMAND_NAME;
        char kind = highlight_kind(scope.role);
        uint8_t color = command ? highlight_command(name, quoted) : HL_PLAIN;
        if (command && color == HL_COMMAND && scope.end == (size_t)rl_point) {
            if (local_command_begins(name)) continue;
            kind = 'b';
        }
        if (color != HL_COMMAND && command) {
            if (i == 0 && color == HL_ALIAS && find_alias(name) && alias_reshapes(find_alias(name))) {
                memset(colors, HL_PLAIN, (size_t)rl_end);
                request->size = 0;
            }
            memset(colors + scope.start, color, (size_t)(scope.end - scope.start));
            if (!request->size) return;
        } else {
            size_t at = request->size + 1u;
            const char *field_text = name;
            char sub_buf[128];
            if (scope.role == HL_SUBCOMMAND_NAME) {
                int wrote = snprintf(sub_buf, sizeof sub_buf, "%s\x1f%s", scope.command, name);
                if (wrote <= 0 || (size_t)wrote >= sizeof sub_buf) continue;
                field_text = sub_buf;
            }
            if (usable && highlight_field(request, kind, field_text)) {
                kinds[request->count] = kind;
                names[request->count] = request->frame + at;
                pending[request->count++] = scope;
            }
        }
    }
    if (!request->count) {
        request->size = 0;
        highlight_shown_count = 0;
        return;
    }
    size_t payload = request->size - 2;
    request->frame[0] = (char)(payload & 255u);
    request->frame[1] = (char)(payload >> 8u);
    memcpy(request->directory, directory, strlen(directory) + 1u);
    bool resolved = same_highlight_request(request, &highlight_resolved);
    if (!resolved) {
        const char *manager = get_string_value("__binit_manager");
        if (manager && manager[0] == '/' && !highlighting_poll) {
            set_highlighting_poll(true);
            binit_ed_install_poll_hook();
        }
    }
    for (size_t i = 0; i < request->count; ++i) {
        uint8_t color = HL_PLAIN;
        if (resolved) {
            color = highlight_path_color(kinds[i], highlight_result[i]);
        } else {
            for (size_t j = 0; j < highlight_shown_count; ++j) {
                if (highlight_shown[j].start == pending[i].start && highlight_shown[j].kind == kinds[i] &&
                    highlight_same_word(j, names[i])) color = highlight_shown[j].color;
            }
        }
        if (color) memset(colors + pending[i].start, color, (size_t)(pending[i].end - pending[i].start));
        if (resolved) {
            highlight_shown[i].start = pending[i].start;
            highlight_shown[i].kind = kinds[i];
            highlight_shown[i].color = color;
            highlight_shown[i].length = strlen(names[i]);
            snprintf(highlight_shown[i].text, sizeof highlight_shown[i].text, "%s", names[i]);
        }
    }
    if (resolved) highlight_shown_count = request->count;
}

struct paint_cursor {
    int row, column, columns;
    bool pending;
};

static void paint_spaces(struct paint_cursor *cursor, int cells)
{
    if (cells <= 0) return;
    for (int i = 0; i < cells; ++i) fputc(' ', rl_outstream);
    if (cursor->pending) *cursor = (struct paint_cursor){cursor->row + 1, 0, cursor->columns, false};
    cursor->column += cells;
    cursor->pending = cursor->column >= cursor->columns;
}

static void paint_text(struct paint_cursor *cursor, const char *text, size_t size)
{
    fwrite(text, 1, size, rl_outstream);
    if (cursor->pending) *cursor = (struct paint_cursor){cursor->row + 1, 0, cursor->columns, false};
    cursor->column += binit_cells(text, size);
    cursor->pending = cursor->column >= cursor->columns;
}

static void paint_color(unsigned int *color, unsigned int wanted, bool styled_plain)
{
    if (wanted == *color) return;
    if ((*color || styled_plain) && (wanted || styled_plain) &&
        (highlighting_extended || highlighting_errors || highlight_custom_styles))
        fputs("\033[0m", rl_outstream);
    *color = wanted;
    const char *style;
    if (wanted >= HL_COLOR_COUNT && wanted < HL_COLOR_COUNT + highlight_pattern_count) {
        style = highlight_patterns[wanted - HL_COLOR_COUNT].sgr;
    } else if (wanted < HL_COLOR_COUNT) {
        style = highlight_overrides[wanted][0] ? highlight_overrides[wanted] : highlight_styles[wanted].sgr;
    } else {
        style = "0";
    }
    fprintf(rl_outstream, "\033[%sm", style);
}

static void apply_highlight_patterns(const char *text, size_t length, uint8_t *colors)
{
    for (size_t p = 0; p < highlight_pattern_count; ++p) {
        const struct highlight_pattern *pat = &highlight_patterns[p];
        if (!pat->length || pat->length > length) continue;
        uint8_t code = (uint8_t)(HL_COLOR_COUNT + p);
        for (size_t i = 0; i + pat->length <= length;) {
            if (memcmp(text + i, pat->text, pat->length) != 0) {
                ++i;
                continue;
            }
            size_t end = i + pat->length;
            if (pat->prefix_wildcard) {
                while (end < length && !strchr(";|&`\n", text[end])) ++end;
            }
            memset(colors + i, code, end - i);
            i = end;
        }
    }
}

static void paint_plain(unsigned int *color, bool styled_plain)
{
    if (*color || styled_plain) fputs("\033[0m", rl_outstream);
    *color = 0;
    if (styled_plain) fprintf(rl_outstream, "\033[%sm", highlight_overrides[HL_PLAIN]);
}

static bool paint_colors(const struct binit_layout *layout, int columns, int *row)
{
    uint8_t all[BINIT_HIGHLIGHT_LIMIT];
    char joined[BINIT_HIGHLIGHT_LIMIT];
    size_t offset = get_current_prompt_level() == 2 ? entered_length : 0;
    if (offset > sizeof all || (size_t)rl_end > sizeof all - offset) return false;
    const char *text = rl_line_buffer;
    if (offset) {
        memcpy(joined, entered_lines, offset);
        memcpy(joined + offset, rl_line_buffer, (size_t)rl_end);
        text = joined;
    }
    size_t length = offset + (size_t)rl_end;
    uint8_t *colors = all + offset;
    if (highlighting_extended) {
        struct binit_highlight_tokens tokens;
        if (!binit_highlight_extended(text, length, offset + (size_t)rl_point, all, &tokens,
                                      binit_ed_alias_lookup, get_string_value("BINIT_SUBCOMMANDS"))) return false;
        size_t kept = 0;
        for (size_t i = 0; i < tokens.count; ++i) {
            if (tokens.items[i].start < offset) continue;
            tokens.items[kept] = tokens.items[i];
            tokens.items[kept].start = (uint16_t)(tokens.items[kept].start - offset);
            tokens.items[kept].end = (uint16_t)(tokens.items[kept].end - offset);
            ++kept;
        }
        tokens.count = kept;
        if (tokens.count) highlight_live(colors, &tokens);
    } else if (alias_context_unknown(text)) memset(colors, 0, (size_t)rl_end);
    else if (!binit_highlight(text, length, all)) return false;
    if (highlighting_errors) binit_highlight_errors(text, length, all);
    if (highlight_pattern_count) apply_highlight_patterns(text, length, all);
    memcpy(painted_colors, colors, (size_t)rl_end);
    painted_length = (size_t)rl_end;
    binit_ed_move_to(row, 0, layout->column[0]);
    unsigned int color = 0;
    bool styled_plain = highlight_overrides[HL_PLAIN][0] != '\0';
    if (styled_plain) fprintf(rl_outstream, "\033[%sm", highlight_overrides[HL_PLAIN]);
    struct paint_cursor cursor = {0, layout->column[0], columns, false};
    for (int r = 0; r < layout->rows; ++r) {
        size_t start = layout->offset[r], end = r + 1 < layout->rows ? layout->offset[r + 1] : (size_t)rl_end;
        if (r > 0 && rl_line_buffer[start - 1] == '\n') {
            paint_plain(&color, styled_plain);
            fprintf(rl_outstream, "\r\033[%dB", r - cursor.row);
            cursor = (struct paint_cursor){r, 0, columns, false};
        } else if (r > 0) {
            if (!cursor.pending) {
                paint_plain(&color, styled_plain);
                paint_spaces(&cursor, columns - cursor.column);
            }
            if (layout->column[r]) {
                paint_color(&color, colors[start - 1], styled_plain);
                paint_spaces(&cursor, layout->column[r]);
            }
        }
        for (size_t i = start; i < end;) {
            if (rl_line_buffer[i] == '\n') {++i; continue;}
            paint_color(&color, colors[i], styled_plain);
            if (rl_line_buffer[i] == '\t') {
                int at = cursor.pending ? 0 : cursor.column, cells = 8 - at % 8;
                paint_spaces(&cursor, cells < columns - at ? cells : columns - at);
                ++i;
                continue;
            }
            size_t next = i + 1u;
            while (next < end && colors[next] == color && rl_line_buffer[next] != '\n' && rl_line_buffer[next] != '\t') ++next;
            paint_text(&cursor, rl_line_buffer + i, next - i);
            i = next;
        }
    }
    fputs("\033[0m", rl_outstream);
    *row = cursor.row;
    return true;
}

int binit_ed_enable_highlighting(void)
{
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    if (!highlight_options()) return EXECUTION_FAILURE;
    highlight_work_reset();
    if (!highlighting_enabled && !binit_ed_suggestions_enabled() && !binit_ed_history_enabled()) binit_ed_install_editor_display();
    highlighting_enabled = true;
    binit_ed_deprep_install();
    return EXECUTION_SUCCESS;
}

void binit_ed_disable_highlighting(void)
{
    highlighting_enabled = false;
    highlighting_extended = false;
    highlight_work_reset();
    binit_highlight_clear();
    if (!binit_ed_suggestions_enabled() && !binit_ed_history_enabled()) binit_ed_remove_editor_display();
    binit_ed_deprep_release();
}

static bool highlight_settled(void)
{
    return !highlight_wanted.size || same_highlight_request(&highlight_wanted, &highlight_resolved);
}

/* A reply cancelled by a key press is dropped without resolving the request,
   so the request is sent again once typing pauses. */
static void highlight_harvest(void)
{
    if (!highlight_pending.size) return;
    char result[BINIT_HIGHLIGHT_TOKENS];
    size_t length = 0;
    int status = binit_path_worker_take(BINIT_PATH_HIGHLIGHT, result, highlight_pending.count, &length);
    if (!status) return;
    if (status == -2) {
        highlight_pending.size = 0;
        return;
    }
    if (status > 0 && length != highlight_pending.count) status = -1;
    bool current = same_highlight_request(&highlight_wanted, &highlight_pending);
    highlight_pending.size = 0;
    if (!current) return;
    highlight_resolved = highlight_wanted;
    if (status < 0) {
        memset(highlight_result, '?', highlight_resolved.count);
        return;
    }
    memcpy(highlight_result, result, highlight_resolved.count);
    if (rl_redisplay_function == binit_ed_redisplay) binit_ed_redisplay();
}

static void highlight_dispatch(void)
{
    if (highlight_pending.size || highlight_settled() || binit_ed_active || binit_ed_input_waiting()) return;
    const char *manager = get_string_value("__binit_manager");
    if (binit_path_worker_start(BINIT_PATH_HIGHLIGHT, manager, highlight_wanted.frame, highlight_wanted.size) < 0) {
        highlight_resolved = highlight_wanted;
        memset(highlight_result, '?', highlight_wanted.count);
        return;
    }
    highlight_pending = highlight_wanted;
    binit_ed_update_fast_poll();
}

void binit_ed_refresh_highlighting(void)
{
    if (!highlighting_poll || binit_ed_active) return;
    highlight_harvest();
    if (highlight_settled()) {
        set_highlighting_poll(false);
        binit_ed_maybe_remove_poll_hook();
        return;
    }
    highlight_dispatch();
}

void binit_ed_highlight_line_end(void)
{
    local_unmatched[0] = '\0';
}

void binit_ed_highlight_unload(void)
{
    highlighting_enabled = false;
    highlighting_extended = false;
    highlight_work_reset();
    binit_highlight_clear();
    binit_ed_remove_editor_display();
}
#else
int binit_ed_enable_highlighting(void)
{
    fputs("binit: highlighting: not built\n", stderr);
    return EXECUTION_FAILURE;
}
void binit_ed_disable_highlighting(void) {}
void binit_ed_refresh_highlighting(void) {}
void binit_ed_highlight_line_end(void) {}
void binit_ed_highlight_unload(void) {}
#endif

static int mode_cells(void)
{
    if (!binit_ed_rl_option("show-mode-in-prompt") || rl_display_prompt != rl_prompt) return 0;
    const char *name = rl_editing_mode == 1 ? "emacs-mode-string" :
                       rl_get_keymap() == vi_insertion_keymap ? "vi-ins-mode-string" : "vi-cmd-mode-string";
    const char *text = rl_variable_value(name);
    return text ? binit_prompt_cells(text) : 0;
}

bool binit_ed_current_layout(struct binit_layout *layout, int *rows, int *columns)
{
    const char *up = rl_get_termcap("up");
    layout_problem = "terminal-cannot-move-up";
    if (!rl_line_buffer || !rl_instream || !up || !*up) return false;
    rl_get_screen_size(rows, columns);
    int prompt = binit_prompt_cells(rl_display_prompt ? rl_display_prompt : ""), mode = mode_cells();
    layout_problem = prompt < 0 ? "prompt-has-unmarked-escapes" : "mode-string-has-unmarked-escapes";
    if (prompt < 0 && MB_CUR_MAX == 1) {
        const char *text = rl_display_prompt ? rl_display_prompt : "", *line = strrchr(text, '\n');
        for (const unsigned char *at = (const unsigned char *)(line ? line + 1 : text); *at; ++at)
            if (*at >= 0x80) {layout_problem = "prompt-text-outside-locale"; break;}
    }
    if (prompt < 0 || mode < 0) return false;
    if (binit_ed_rl_option("mark-modified-lines") && current_history() && rl_undo_list) ++prompt;
    layout_problem = "line-has-tabs-or-control-characters";
    if (!binit_layout(prompt + mode, *columns, rl_line_buffer, (size_t)rl_end, (size_t)rl_point, layout)) return false;
    layout_problem = "line-taller-than-screen";
    if (layout->rows > *rows - 1) return false;
    layout_problem = "horizontal-scroll-mode";
    if (binit_ed_rl_option("horizontal-scroll-mode") && (layout->rows != 1 || layout->end.column >= *columns - 1)) return false;
    layout_problem = "";
    return true;
}

void binit_ed_move_to(int *row, int to_row, int to_column)
{
    if (to_row < *row) fprintf(rl_outstream, "\033[%dA", *row - to_row);
    else if (to_row > *row) fprintf(rl_outstream, "\033[%dB", to_row - *row);
    *row = to_row;
    fprintf(rl_outstream, "\033[%dG", to_column + 1);
}

void binit_ed_record_entered_line(void)
{
    if (!interactive_shell || executing_builtin || running_trap || parse_and_execute_level || !rl_line_buffer) return;
    if (get_current_prompt_level() == 1) {
        entered_length = 0;
        entered_known = true;
    }
    size_t length = rl_end > 0 ? (size_t)rl_end : 0;
    if (!entered_known || length + 1u > sizeof entered_lines - entered_length) {
        entered_known = false;
        return;
    }
    memcpy(entered_lines + entered_length, rl_line_buffer, length);
    entered_length += length;
    entered_lines[entered_length++] = '\n';
}

bool binit_ed_overlay_prompt(void)
{
    int level = get_current_prompt_level();
    return level == 1 || (level == 2 && entered_known && entered_length > 0);
}

static bool draw_ghost(const char *suffix, int available)
{
    size_t length = strnlen(suffix, 1025);
    int used;
    size_t size = binit_fit(suffix, length, available, &used);
    bool ellipsis = size < length && available > 0 && binit_cells("\xe2\x80\xa6", 3) == 1;
    if (ellipsis) size = binit_fit(suffix, length, available - 1, &used);
    if (!size && !ellipsis) return false;
    fprintf(rl_outstream, "%s%.*s%s\033[0m", binit_ed_panel_color() ? binit_ed_suggestion_style() : "\033[2m",
            (int)size, suffix, ellipsis ? "\xe2\x80\xa6" : "");
    return true;
}

static void reset_display(void)
{
    rl_clear_visible_line();
    fputs("\033[J", rl_outstream);
    rl_on_new_line();
    rl_redisplay();
    colors_painted = suggestion_visible = history_painted = false;
}

static bool resizing(void)
{
    if (RL_ISSTATE(RL_STATE_SIGHANDLER)) return true;
    if (!RL_ISSTATE(RL_STATE_READCMD)) return false;
    return (&_rl_handling_signal ? _rl_handling_signal : rl_pending_signal()) == SIGWINCH;
}

static void prepare_resize(void)
{
    static int seen_rows, seen_columns;
    int rows, columns;
    rl_get_screen_size(&rows, &columns);
    bool resized = seen_columns && (rows != seen_rows || columns != seen_columns);
    seen_rows = rows;
    seen_columns = columns;
    if (!resized || !resizing() || !rl_outstream) return;
    struct binit_layout layout;
    int lines = binit_ed_current_layout(&layout, &rows, &columns) ? layout.cursor.row : 0;
    int prompt_rows = binit_prompt_rows(rl_display_prompt ? rl_display_prompt : "", columns);
    if (prompt_rows >= 0) lines += prompt_rows;
    else for (const char *p = rl_display_prompt; p && *p; ++p) lines += *p == '\n';
    if (lines > 0) fprintf(rl_outstream, "\033[%dA", lines);
    fputs("\r\033[J", rl_outstream);
    rl_on_new_line();
    colors_painted = suggestion_visible = history_painted = false;
}

static void prepare_redisplay(void)
{
    static char reinitialized[256];
    const char *term = get_string_value("TERM"), *up = rl_get_termcap("up");
    if ((!up || !*up) && term && *term && strcmp(term, "dumb") != 0 && strlen(term) < sizeof reinitialized &&
        strcmp(term, reinitialized) != 0) {
        snprintf(reinitialized, sizeof reinitialized, "%s", term);
        rl_voidfunc_t *custom = rl_redisplay_function;
        rl_redisplay_function = rl_redisplay;
        rl_reset_terminal(NULL);
        rl_redisplay_function = custom;
        up = rl_get_termcap("up");
        if (up && *up) reinitialized[0] = '\0';
    }
    prepare_resize();
}

void binit_ed_show_job_notices(void)
{
    if (!notices_held || !rl_outstream || binit_ed_active) return;
    int living = count_all_jobs();
    if (!living && !notice_watch) return;
    notice_watch = living > 0;
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return;
    fcntl(ends[1], F_SETFL, fcntl(ends[1], F_GETFL) | O_NONBLOCK);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    if (saved >= 0 && dup2(ends[1], STDERR_FILENO) >= 0) {
        int was_interactive = interactive;
        interactive = 1;
        notify_and_cleanup(-1);
        interactive = was_interactive;
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
    }
    if (saved >= 0) close(saved);
    close(ends[1]);
    char text[8192];
    size_t size = 0;
    ssize_t got;
    while (size < sizeof text && (got = read(ends[0], text + size, sizeof text - size)) > 0) size += (size_t)got;
    close(ends[0]);
    if (!size) return;
    rl_clear_visible_line();
    fwrite(text, 1, size, rl_outstream);
    fflush(rl_outstream);
    rl_on_new_line();
    rl_forced_update_display();
}

void binit_ed_hold_job_notices(void)
{
    if (notices_held || !asynchronous_notification || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level) return;
    asynchronous_notification = 0;
    notices_held = true;
    notice_watch = count_all_jobs() > 0;
    if (notice_watch) {
        notice_poll = true;
        binit_ed_install_poll_hook();
    }
}

void binit_ed_release_job_notices(void)
{
    if (!notices_held) return;
    notices_held = false;
    notice_watch = false;
    if (!asynchronous_notification) asynchronous_notification = 1;
    if (notice_poll) {
        notice_poll = false;
        binit_ed_maybe_remove_poll_hook();
    }
}

static void redisplay_line(void)
{
    if (binit_ed_poll_removal_deferred() && !binit_ed_poll_running()) binit_ed_remove_poll_hook();
    binit_ed_history_scan_forget();
    line_snapshot_due = true;
    binit_ed_hold_job_notices();
    prepare_redisplay();
    redisplay_running = true;
    rl_voidfunc_t *prev = binit_ed_previous_redisplay();
    if (prev && prev != binit_ed_redisplay) prev();
    else rl_redisplay();
    redisplay_running = false;
#ifdef BINIT_HIGHLIGHT
    if (highlighting_extended) {
        highlight_wanted.size = 0;
        if (!rl_end) highlight_work_reset();
    }
#endif
    if (!interactive_shell || executing_builtin || running_trap || parse_and_execute_level || !binit_ed_overlay_prompt() || !rl_outstream) return;
    struct binit_layout layout;
    int rows, columns;
    if (!binit_ed_current_layout(&layout, &rows, &columns)) {
        binit_ed_history_reset_matches();
        if (colors_painted || suggestion_visible || history_painted) reset_display();
        return;
    }
    bool searching = RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH);
    const char *items[5] = {0};
    const char *suffix = searching ? NULL : binit_ed_history_suggestion();
    size_t matches = binit_ed_history_panel(items, &layout, rows, columns, searching);
    bool colors = false;
#ifdef BINIT_HIGHLIGHT
    colors = highlighting_enabled && !searching && rl_end > 0 && binit_ed_panel_color();
#endif
    if (!rl_end) colors_painted = false;
    if (!colors && !suffix && !matches && !suggestion_visible && !history_painted) return;
    int row = layout.cursor.row;
#ifdef BINIT_HIGHLIGHT
    if (colors && paint_colors(&layout, columns, &row)) colors_painted = true;
#endif
    binit_ed_move_to(&row, layout.end.row, layout.end.column);
    fputs(history_painted && !matches ? "\033[J" : "\033[K", rl_outstream);
    suggestion_visible = suffix && draw_ghost(suffix, columns - layout.end.column - 1);
    ghost_column = layout.end.column;
    ghost_on_blank_row = layout.end.column == 0 && layout.end.row > 0;
    if (matches) binit_ed_history_draw(items, matches, columns, &row);
    else history_painted = false;
    binit_ed_move_to(&row, layout.cursor.row, layout.cursor.column);
    fflush(rl_outstream);
}

static bool prompt_poll;

bool binit_ed_prompt_poll(void) { return prompt_poll; }

void binit_ed_prompt_notice_armed(void)
{
    prompt_poll = true;
    /* The accepted line must end the request, so its result never describes the old state. */
    binit_ed_deprep_install();
    binit_ed_install_poll_hook();
    binit_ed_update_fast_poll();
}

extern int promptvars __attribute__((weak));

/* Only the top-level command reader, waiting for a key, may get a new prompt. */
static bool prompt_can_change(void)
{
    return interactive_shell && !executing_builtin && !running_trap && !parse_and_execute_level &&
           get_current_prompt_level() == 1 && !binit_ed_active && !(interrupt_state || terminating_signal) &&
           rl_prompt && rl_display_prompt == rl_prompt && rl_outstream && RL_ISSTATE(RL_STATE_READCMD) &&
           !RL_ISSTATE(RL_STATE_ISEARCH | RL_STATE_NSEARCH | RL_STATE_COMPLETING | RL_STATE_SIGHANDLER |
                       RL_STATE_DONE | RL_STATE_CALLBACK | RL_STATE_MACROINPUT | RL_STATE_NUMERICARG |
                       RL_STATE_MOREINPUT | RL_STATE_DISPATCHING | RL_STATE_MULTIKEY | RL_STATE_VIMOTION |
                       RL_STATE_CHARSEARCH);
}

/* Replaces the segment text at the start of the shown prompt and draws it again in place.
   PS1 is not decoded again, so command substitutions in it do not run a second time; a
   prompt that no longer starts with the segment text keeps its old value until the next one. */
static void repaint_prompt(const char *old, const char *text)
{
    static const char marker[] = "${BINIT_PROMPT_TEXT}";
    const char *ps1 = get_string_value("PS1");
    size_t old_length = strlen(old);
    if (!&promptvars || !promptvars || !ps1 || strncmp(ps1, marker, sizeof marker - 1) != 0 ||
        strncmp(rl_prompt, old, old_length) != 0) return;
    const char *rest = rl_prompt + old_length;
    size_t text_length = strlen(text), rest_length = strlen(rest);
    char *prompt = malloc(text_length + rest_length + 1u);
    if (!prompt) return;
    memcpy(prompt, text, text_length);
    memcpy(prompt + text_length, rest, rest_length + 1u);
    struct binit_layout layout;
    int rows, columns, above = -1, wanted = -1;
    if (binit_ed_current_layout(&layout, &rows, &columns) && binit_prompt_cells(prompt) >= 0) {
        above = binit_prompt_rows(rl_prompt, columns);
        wanted = binit_prompt_rows(prompt, columns);
    }
    if (above < 0 || wanted < 0 || layout.rows + 1 + (above > wanted ? above : wanted) >= rows) {
        free(prompt);
        return;
    }
    rl_clear_visible_line();
    if (above) fprintf(rl_outstream, "\033[%dA", above);
    fputs("\r\033[J", rl_outstream);
    rl_set_prompt(prompt);
    free(prompt);
    rl_forced_update_display();
    fflush(rl_outstream);
}

void binit_ed_refresh_prompt(void)
{
    if (!prompt_poll) return;
    if (!binit_prompt_worker_notify_pending() && !binit_prompt_worker_notice_ready()) {
        prompt_poll = false;
        binit_ed_maybe_remove_poll_hook();
        binit_ed_deprep_release();
        return;
    }
    if (!prompt_can_change() || binit_ed_input_waiting()) return;
    char command[160];
    if (!binit_prompt_worker_take_notice(command, sizeof command)) return;
    /* Kept until the next refresh: Ctrl-C can leave the callback without returning here. */
    static char *old;
    const char *before = get_string_value("BINIT_PROMPT_TEXT");
    free(old);
    old = strdup(before ? before : "");
    if (!old) return;
    binit_ed_run_wait_dispatch(command, WAIT_REDRAW_NONE, true);
    const char *after = get_string_value("BINIT_PROMPT_TEXT");
    if (after && strcmp(old, after) != 0 && prompt_can_change()) repaint_prompt(old, after);
}

/* Lookups for the new line start once it is on screen, so typing never waits for them. */
void binit_ed_redisplay(void)
{
    if (redisplay_running) {prepare_resize(); rl_redisplay(); return;}
    redisplay_line();
#ifdef BINIT_HIGHLIGHT
    if (highlighting_poll) highlight_dispatch();
#endif
    if (binit_ed_suggestions_enabled()) binit_ed_dispatch_path_suggestion();
}

void binit_ed_take_line_snapshot(bool interrupted)
{
    if (!line_snapshot_due || !rl_line_buffer || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level) return;
    line_snapshot_due = false;
    line_snapshot_latest ^= 1u;
    struct line_snapshot *snapshot = &line_snapshots[line_snapshot_latest];
    size_t end = rl_end > 0 ? (size_t)rl_end : 0;
    if (end >= sizeof snapshot->line) end = sizeof snapshot->line - 1;
    snapshot->taken = true;
    snapshot->interrupted = interrupted;
    memcpy(snapshot->line, rl_line_buffer, end);
    snapshot->line[end] = '\0';
    snapshot->end = end;
    snapshot->point = rl_point > 0 ? (size_t)rl_point : 0;
    snprintf(snapshot->prompt, sizeof snapshot->prompt, "%s", rl_display_prompt ? rl_display_prompt : "");
    snapshot->level = get_current_prompt_level();
    const char *debug = trap_list[NSIG];
    snprintf(snapshot->debug_trap, sizeof snapshot->debug_trap, "%s",
             (uintptr_t)debug <= 1u ? (debug ? "ignored" : "none") : debug);
    rl_get_screen_size(&snapshot->rows, &snapshot->columns);
    Keymap map = rl_get_keymap();
    snapshot->keymap = rl_editing_mode == 1 ? "emacs" : map == vi_movement_keymap ? "vi-command" : "vi-insert";
    struct binit_layout layout;
    int rows, columns;
    snapshot->layout = binit_ed_current_layout(&layout, &rows, &columns) ? "" : layout_problem;
    const char *suffix = binit_ed_history_suggestion();
    snprintf(snapshot->ghost, sizeof snapshot->ghost, "%s", suffix ? suffix : "");
    snapshot->ghost_problem = suffix ? suggestion_visible ? "" : "found-but-not-drawn" : binit_ed_suggestion_problem();
    snapshot->colored = colors_painted && painted_length == end;
    if (snapshot->colored) memcpy(snapshot->colors, painted_colors, end);
}

void binit_ed_deprep_clear_overlays(bool interrupted, bool done)
{
    if (interrupted) {
        if (suggestion_visible) fputs("\033[J", rl_outstream);
        else if (history_painted) fputs("\0337\r\n\033[J\0338", rl_outstream);
    } else if (done) {
        if (suggestion_visible && !ghost_on_blank_row) fprintf(rl_outstream, "\033[A\033[%dG\033[K\033[B\r", ghost_column + 1);
        if (history_painted || (suggestion_visible && ghost_on_blank_row)) fputs("\033[J", rl_outstream);
    }
    colors_painted = suggestion_visible = history_painted = false;
}

static void report_quoted(const char *text, size_t length)
{
    putchar('\'');
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '\'') printf("\\%c", c);
        else if (c < 0x20 || c == 0x7f) printf("\\x%02x", c);
        else putchar(c);
    }
    puts("'");
}

static void report_text(const char *name, const char *text, size_t length)
{
    printf("%-14s", name);
    report_quoted(text, length);
}

static const char *binding_name(rl_command_func_t *function)
{
    if (!function) return "unbound";
    if (function == binit_ed_native_complete) return "binit-complete";
    if (function == binit_ed_history_tab) return "binit-history-or-complete";
    if (function == binit_ed_accept_or_forward_char || function == binit_ed_accept_or_self_insert ||
        function == binit_ed_accept_or_end_of_line)
        return "binit-accept-suggestion";
    if (function == binit_ed_accept_word_or_forward_word) return "binit-accept-word";
    if (function == binit_ed_history_search) return "binit-history-search";
    static char name[64];
    const char **names = rl_funmap_names();
    const char *found = "shell-command-or-other";
    for (size_t i = 0; names && names[i]; ++i)
        if (rl_named_function(names[i]) == function) {
            snprintf(name, sizeof name, "%s", names[i]);
            found = name;
            break;
        }
    free(names);
    return found;
}

void binit_ed_print_report(void)
{
    static const char *variables[] = {"editing-mode", "show-mode-in-prompt", "horizontal-scroll-mode",
        "mark-modified-lines", "completion-ignore-case", "show-all-if-ambiguous", "menu-complete-display-prefix",
        "enable-bracketed-paste", "bind-tty-special-chars", "keyseq-timeout", "colored-stats"};
    static const struct {const char *name, *sequence;} keys[] = {{"tab", "\t"}, {"enter", "\r"}, {"space", " "},
        {"right", "\033[C"}, {"end", "\033[F"}, {"ctrl-f", "\006"}, {"ctrl-e", "\005"}, {"ctrl-r", "\022"},
        {"up", "\033[A"}, {"ctrl-right", "\033[1;5C"}};
    const struct line_snapshot *snapshot = &line_snapshots[line_snapshot_latest];
    if (snapshot->taken && strstr(snapshot->line, "editor report")) snapshot = &line_snapshots[line_snapshot_latest ^ 1u];
    printf("%-14s%s\n%-14s%s\n", "suggestions", binit_ed_suggestions_enabled() ? "on" : "off",
           "highlighting", highlighting_enabled ? "on" : "off");
    if (!snapshot->taken) {
        printf("%-14s%s\n", "line", binit_ed_deprep_active() ? "none recorded" : "none recorded, suggestions and highlighting are off");
    } else {
        report_text("line", snapshot->line, snapshot->end);
        printf("%-14s%zu of %zu\n", "cursor", snapshot->point, snapshot->end);
        printf("%-14s%s\n", "ended", snapshot->interrupted ? "ctrl-c" : "enter");
        report_text("prompt", snapshot->prompt, strlen(snapshot->prompt));
        printf("%-14s%s\n", "prompt-line", snapshot->level == 2 ? "PS2" : "PS1");
        report_text("debug-trap", snapshot->debug_trap, strlen(snapshot->debug_trap));
        printf("%-14s%d columns, %d rows\n", "screen", snapshot->columns, snapshot->rows);
        printf("%-14s%s\n", "keymap", snapshot->keymap);
        printf("%-14s%s\n", "layout", snapshot->layout[0] ? snapshot->layout : "ok");
        if (snapshot->ghost[0]) report_text("suggestion", snapshot->ghost, strlen(snapshot->ghost));
        if (snapshot->ghost_problem[0])
            printf("%-14s%s%s\n", snapshot->ghost[0] ? "" : "suggestion", snapshot->ghost[0] ? "" : "none: ",
                   snapshot->ghost_problem);
#ifdef BINIT_HIGHLIGHT
        if (!snapshot->colored) printf("%-14snone\n", "colors");
        for (size_t start = 0, i = 1; snapshot->colored && start < snapshot->end; ++i) {
            if (i < snapshot->end && snapshot->colors[i] == snapshot->colors[start]) continue;
            uint8_t color = snapshot->colors[start];
            char label[64];
            snprintf(label, sizeof label, "%s",
                     color < HL_COLOR_COUNT ? highlight_styles[color].name :
                     (color < HL_COLOR_COUNT + highlight_pattern_count ? "pattern" : "unknown"));
            printf("%-14s%zu-%zu %-11s", start ? "" : "colors", start, i, label);
            report_quoted(snapshot->line + start, i - start);
            start = i;
        }
#endif
    }
    for (size_t i = 0; i < sizeof variables / sizeof *variables; ++i) {
        const char *value = rl_variable_value(variables[i]);
        printf("%-14s%s %s\n", i ? "" : "readline", variables[i], value ? value : "unset");
    }
    Keymap map = rl_get_keymap_by_name(rl_editing_mode == 1 ? "emacs-standard" : "vi-insert");
    for (size_t i = 0; map && i < sizeof keys / sizeof *keys; ++i)
        printf("%-14s%-11s%s\n", i ? "" : "keys", keys[i].name, binding_name(binit_ed_bound_function(map, keys[i].sequence)));
}

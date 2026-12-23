#include "editor_internal.h"

static bool history_enabled, history_owns_suggestions, history_dismissed, history_live;
static enum binit_match history_method;
static bool history_context_enabled, history_delete_enabled;
static enum binit_history_scope history_scope;
static struct binit_history_context_entry history_context[1000];
static struct binit_history_context_entry persisted_context[512];
static size_t persisted_context_count;
static bool persisted_context_loaded;
static const HIST_ENTRY *history_last_entry;
static char *history_last_directory;
static long history_command_started;
static bool history_input_enabled;
static char history_line[4097];
static struct binit_binding history_tabs[2], history_searches[2];
static size_t history_matches;

bool binit_ed_history_enabled(void) { return history_enabled; }
bool binit_ed_history_live(void) { return history_live; }
bool binit_ed_history_context_enabled(void) { return history_context_enabled; }
bool binit_ed_history_delete_enabled(void) { return history_delete_enabled; }
bool binit_ed_history_input_enabled(void) { return history_input_enabled; }
void binit_ed_set_history_owns_suggestions(bool owns) { history_owns_suggestions = owns; }
void binit_ed_history_reset_matches(void) { history_matches = 0; }
struct binit_binding *binit_ed_history_tab_binding(size_t index) { return &history_tabs[index]; }

void binit_ed_history_line_end(void)
{
    history_dismissed = false;
    history_line[0] = '\0';
}

void binit_ed_history_mark_command_started(void)
{
    if (history_context_enabled) history_command_started = binit_ed_milliseconds();
}

static struct binit_history_context_entry *history_context_slot(int offset)
{
    return &history_context[((unsigned int)history_base + (unsigned int)offset) % 1000u];
}

const struct binit_history_context_entry *binit_ed_history_context_at(HIST_ENTRY *current, int offset)
{
    const struct binit_history_context_entry *entry = history_context_slot(offset);
    return history_context_enabled && entry->entry == current && entry->line &&
        entry->time == history_get_time(current) && !strcmp(entry->line, current->line) ? entry : NULL;
}

static void load_persisted_history(void)
{
    if (!history_context_enabled || persisted_context_loaded) return;
    const char *manager = get_string_value("__binit_manager");
    const char *home = get_string_value("HOME");
    const char *xdg_state = get_string_value("XDG_STATE_HOME");
    if (!manager || manager[0] != '/' || !home || home[0] != '/') return;
    persisted_context_loaded = true;
    char req[8300];
    int req_len = snprintf(req, sizeof req, "hload%c%s%c%s%c512%c",
                           '\0', xdg_state ? xdg_state : "", '\0', home, '\0', '\0');
    if (req_len <= 0 || (size_t)req_len >= sizeof req) return;
    char *reply = malloc(65537u);
    if (!reply) return;
    size_t reply_len = 0;
    if (binit_daemon_rpc(manager, req, (size_t)req_len, reply, 65537u, &reply_len, 60) == 0 && reply_len > 1) {
        char *p = reply;
        while (*p && persisted_context_count < sizeof persisted_context / sizeof *persisted_context) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *t1 = strchr(p, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
            if (t1 && t2 && t3 && t4 && t4[1]) {
                *t1 = *t2 = *t3 = *t4 = '\0';
                char *dir_copy = strdup(t3 + 1);
                char *cmd_copy = strdup(t4 + 1);
                if (dir_copy && cmd_copy) {
                    persisted_context[persisted_context_count++] = (struct binit_history_context_entry){
                        .entry = NULL,
                        .line = cmd_copy,
                        .directory = dir_copy,
                        .time = (time_t)strtoll(p, NULL, 10),
                        .status = atoi(t1 + 1),
                        .duration_ms = strtol(t2 + 1, NULL, 10),
                    };
                } else {
                    free(dir_copy);
                    free(cmd_copy);
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
    }
    free(reply);
}

static void persist_history_record(const char *cwd, const char *status, long duration_ms,
                                   time_t when, const char *cmd)
{
    const char *manager = get_string_value("__binit_manager");
    const char *home = get_string_value("HOME");
    const char *xdg_state = get_string_value("XDG_STATE_HOME");
    if (!manager || manager[0] != '/' || !home || home[0] != '/') return;
    if (when <= 0) when = time(NULL);
    static char req[16384];
    size_t pos = 0;
    const char *parts[7];
    char dur_buf[32], ts_buf[32];
    snprintf(dur_buf, sizeof dur_buf, "%ld", duration_ms);
    snprintf(ts_buf, sizeof ts_buf, "%jd", (intmax_t)when);
    parts[0] = "hrec";
    parts[1] = xdg_state ? xdg_state : "";
    parts[2] = home;
    parts[3] = cwd;
    parts[4] = status;
    parts[5] = dur_buf;
    parts[6] = ts_buf;
    for (size_t i = 0; i < 7; ++i) {
        size_t n = strlen(parts[i]) + 1u;
        if (n > sizeof req - pos) return;
        memcpy(req + pos, parts[i], n);
        pos += n;
    }
    size_t cmd_n = strlen(cmd) + 1u;
    if (cmd_n > sizeof req - pos) return;
    memcpy(req + pos, cmd, cmd_n);
    pos += cmd_n;
    char reply[32];
    size_t reply_len = 0;
    (void)binit_daemon_rpc(manager, req, pos, reply, sizeof reply, &reply_len, 40);
}

const struct binit_history_context_entry *binit_ed_history_context_for(const char *line)
{
    HIST_ENTRY **entries = history_list();
    if (history_context_enabled && entries)
        for (int j = history_length - 1, lower = history_length > 1000 ? history_length - 1000 : 0; j >= lower; --j)
            if (entries[j]->line == line) {
                const struct binit_history_context_entry *found = binit_ed_history_context_at(entries[j], j);
                if (found) return found;
            }
    if (history_context_enabled) {
        load_persisted_history();
        for (size_t i = 0; i < persisted_context_count; ++i)
            if (persisted_context[i].line &&
                (persisted_context[i].line == line || strcmp(persisted_context[i].line, line) == 0))
                return &persisted_context[i];
    }
    return NULL;
}

time_t binit_ed_history_time_for(const char *line)
{
    HIST_ENTRY **entries = history_list();
    if (entries) {
        int lower = history_length > 1000 ? history_length - 1000 : 0;
        for (int j = history_length - 1; j >= lower; --j)
            if (entries[j]->line == line) return history_get_time(entries[j]);
    }
    if (history_context_enabled) {
        load_persisted_history();
        for (size_t i = 0; i < persisted_context_count; ++i)
            if (persisted_context[i].line &&
                (persisted_context[i].line == line || strcmp(persisted_context[i].line, line) == 0))
                return persisted_context[i].time;
    }
    return 0;
}

/* The helper replaces control characters with spaces in the commands it returns, so two commands
   that differ only there share one picker row and are deleted together. */
static bool same_command(const char *line, const char *other)
{
    for (; *line && *other; ++line, ++other) {
        unsigned char a = (unsigned char)*line, b = (unsigned char)*other;
        if ((a < ' ' || a == 0x7f ? ' ' : a) != (b < ' ' || b == 0x7f ? ' ' : b)) return false;
    }
    return *line == *other;
}

/* Deletes a command from the context every shell shares: this shell's copy and the file. */
static void forget_persisted_line(const char *line)
{
    size_t kept = 0;
    for (size_t i = 0; i < persisted_context_count; ++i) {
        if (persisted_context[i].line && same_command(persisted_context[i].line, line)) {
            free(persisted_context[i].line);
            free(persisted_context[i].directory);
        } else {
            persisted_context[kept++] = persisted_context[i];
        }
    }
    for (size_t i = kept; i < persisted_context_count; ++i)
        persisted_context[i] = (struct binit_history_context_entry){0};
    persisted_context_count = kept;
    const char *manager = get_string_value("__binit_manager"), *home = get_string_value("HOME");
    const char *state = get_string_value("XDG_STATE_HOME");
    if (!manager || manager[0] != '/' || !home || home[0] != '/') return;
    const char *fields[] = {"hdel", state ? state : "", home, line};
    static char request[16384];
    size_t size = 0;
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
        size_t length = strlen(fields[i]) + 1u;
        if (length > sizeof request - size) return;
        memcpy(request + size, fields[i], length);
        size += length;
    }
    char reply[32];
    size_t reply_length = 0;
    /* The user is waiting for this one, and a record left behind is a deletion that failed. */
    if (binit_daemon_rpc(manager, request, size, reply, sizeof reply, &reply_length, 1000) != 0) rl_ding();
}

void binit_ed_select_history_delete(struct binit_context *ctx)
{
    size_t choice = binit_menu_choice(&ctx->menu);
    HIST_ENTRY **entries = history_list();
    if (!choice) return;
    const char *line = ctx->menu.values[choice - 1];
    for (int i = history_length - 1; entries && i >= 0; --i) {
        if (entries[i]->line != line) continue;
        free(ctx->delete_text);
        ctx->delete_text = strdup(line);
        ctx->delete_pending = ctx->delete_text != NULL;
        return;
    }
    for (size_t i = 0; i < persisted_context_count; ++i) {
        if (persisted_context[i].line != line) continue;
        free(ctx->delete_text);
        ctx->delete_text = strdup(line);
        ctx->delete_pending = ctx->delete_text != NULL;
        return;
    }
}

static void drop_context_slot(int offset)
{
    struct binit_history_context_entry carry = {0};
    int first = history_length - 1000 > offset ? history_length - 1000 : offset;
    for (int j = history_length; j >= first; --j) {
        struct binit_history_context_entry *slot = history_context_slot(j);
        struct binit_history_context_entry saved = *slot;
        *slot = carry;
        carry = saved;
    }
    free(carry.line);
    free(carry.directory);
}

/* The picker shows a repeated command once, so deleting its row deletes every copy: a command
   removed because it held a secret must not come back with the Up key. */
void binit_ed_delete_history_line(const struct binit_context *ctx)
{
    if (history_context_enabled) forget_persisted_line(ctx->delete_text);
    /* Bash appends this many lines to HISTFILE on exit, and counts every deletion against them,
       a line loaded from the file included. Only lines of this session may lower it. */
    int session = history_lines_this_session, loaded = history_length - session;
    for (int i = history_length - 1; i >= 0; --i) {
        HIST_ENTRY **entries = history_list();
        if (!entries || i >= history_length || !entries[i]->line || !same_command(entries[i]->line, ctx->delete_text)) continue;
        if (!bash_delete_histent(i)) continue;
        if (i >= loaded) --session;
        if (history_context_enabled) drop_context_slot(i);
    }
    history_lines_this_session = session > 0 ? session : 0;
    /* The entry that is last now was recorded when it ran. */
    HIST_ENTRY **left = history_list();
    history_last_entry = left && history_length > 0 ? left[history_length - 1] : NULL;
}

void binit_ed_clear_history_context(void)
{
    for (size_t i = 0; i < sizeof history_context / sizeof *history_context; ++i) {
        free(history_context[i].line);
        free(history_context[i].directory);
        history_context[i] = (struct binit_history_context_entry){0};
    }
    for (size_t i = 0; i < persisted_context_count; ++i) {
        free(persisted_context[i].line);
        free(persisted_context[i].directory);
        persisted_context[i] = (struct binit_history_context_entry){0};
    }
    persisted_context_count = 0;
    persisted_context_loaded = false;
    free(history_last_directory);
    history_last_directory = NULL;
    history_last_entry = NULL;
}

static void history_record(const char *status, const char *cwd, long duration_ms)
{
    if (!history_context_enabled || strlen(cwd) > 4096) return;
    HIST_ENTRY **entries = history_list();
    HIST_ENTRY *current = entries && history_length > 0 ? entries[history_length - 1] : NULL;
    if (history_last_directory && current && current != history_last_entry && current->line &&
        strnlen(current->line, 4097) <= 4096) {
        struct binit_history_context_entry *entry = history_context_slot(history_length - 1);
        free(entry->line);
        free(entry->directory);
        *entry = (struct binit_history_context_entry){current, strdup(current->line), strdup(history_last_directory),
                                                      history_get_time(current), atoi(status), duration_ms};
        if (!entry->directory) {free(entry->line); entry->line = NULL;}
        else persist_history_record(history_last_directory, status, duration_ms, entry->time, current->line);
    }
    history_last_entry = current;
    if (!history_last_directory || strcmp(history_last_directory, cwd) != 0) {
        free(history_last_directory);
        history_last_directory = strdup(cwd);
    }
}

void binit_ed_record_prompt_history(void)
{
    long duration_ms = 0;
    if (history_command_started > 0) {
        long now = binit_ed_milliseconds();
        if (now > history_command_started) duration_ms = now - history_command_started;
        history_command_started = 0;
    }
    if (!history_input_enabled) return;
    const char *cwd = get_string_value("PWD");
    const char *status = get_string_value("BINIT_LAST_STATUS");
    if (cwd && status && *status && strlen(status) <= 3 && strspn(status, "0123456789") == strlen(status))
        history_record(status, cwd, duration_ms);
}

void binit_ed_history_input_hook_update(bool enable)
{
    history_input_enabled = enable;
    if (enable) binit_ed_install_pre_input_hook();
    else binit_ed_remove_unused_pre_input_hook();
}

static bool parse_history_scope(const char *name, enum binit_history_scope *scope)
{
    if (!name || strcmp(name, "all") == 0) *scope = HISTORY_ALL;
    else if (strcmp(name, "directory") == 0) *scope = HISTORY_DIRECTORY;
    else if (strcmp(name, "session") == 0) *scope = HISTORY_SESSION;
    else return false;
    return true;
}

bool binit_ed_history_options(void)
{
    const char *method = get_string_value("BINIT_HISTORY_MATCH");
    const char *context = get_string_value("BINIT_HISTORY_CONTEXT");
    const char *delete = get_string_value("BINIT_HISTORY_DELETE");
    enum binit_match match = BINIT_LITERAL;
    enum binit_history_scope scope;
    if (method && strcmp(method, "literal") != 0) {
        if (strcmp(method, "words") == 0) match = BINIT_WORDS;
        else if (strcmp(method, "fuzzy") == 0) match = BINIT_FUZZY;
        else {builtin_error("BINIT_HISTORY_MATCH must be literal, words or fuzzy"); return false;}
    }
    if (!parse_history_scope(get_string_value("BINIT_HISTORY_SCOPE"), &scope)) {
        builtin_error("BINIT_HISTORY_SCOPE must be all, directory or session");
        return false;
    }
    if (scope != HISTORY_ALL && (!context || strcmp(context, "1") != 0)) {
        builtin_error("history scope requires BINIT_HISTORY_CONTEXT=1");
        return false;
    }
    history_method = match;
    history_scope = scope;
    history_context_enabled = context && strcmp(context, "1") == 0;
    history_delete_enabled = delete && strcmp(delete, "1") == 0;
    return true;
}

static bool history_try_append(const char **items, size_t *count, size_t limit,
                               uint16_t *slots, size_t mask, const char *line,
                               const char *query, bool picker_search)
{
    if (!line || !*line || *count >= limit) return false;
    size_t length = strnlen(line, 4097);
    if (length > 4096) return false;
    if (!picker_search && history_method == BINIT_LITERAL ? !strcasestr(line, query) :
        !binit_query_matches(line, query, history_method)) return false;
    if (binit_cells(line, length) < 0) return false;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t j = 0; j < length; ++j) hash = (hash ^ (unsigned char)line[j]) * UINT64_C(1099511628211);
    size_t slot = hash & mask;
    while (slots[slot] && strcmp(items[slots[slot] - 1], line) != 0)
        slot = (slot + 1) & mask;
    if (!slots[slot]) {
        items[(*count)++] = line;
        slots[slot] = (uint16_t)*count;
        return true;
    }
    return false;
}

static size_t history_collect(const char **items, size_t limit, const char *query,
                              enum binit_history_scope scope, bool picker_search)
{
    HIST_ENTRY **entries = history_list();
    bool full_search = picker_search && scope == HISTORY_ALL;
    int lower = !full_search && history_length > BINIT_HISTORY_RESULTS ? history_length - BINIT_HISTORY_RESULTS : 0;
    uint16_t slots[2048];
    size_t mask = limit <= 5 ? 15 : 2047;
    memset(slots, 0, (mask + 1) * sizeof *slots);
    size_t count = 0;
    const char *cwd = scope == HISTORY_DIRECTORY ? get_string_value("PWD") : NULL;
    for (int i = history_length - 1; entries && i >= lower && count < limit; --i) {
        const char *line = entries[i]->line;
        if (!line || !*line) continue;
        if (scope != HISTORY_ALL) {
            const struct binit_history_context_entry *entry = binit_ed_history_context_at(entries[i], i);
            if (!entry || (scope == HISTORY_DIRECTORY && (!cwd || strcmp(entry->directory, cwd) != 0))) continue;
        }
        history_try_append(items, &count, limit, slots, mask, line, query, picker_search);
    }
    if (scope == HISTORY_DIRECTORY && history_context_enabled && cwd && count < limit) {
        load_persisted_history();
        for (size_t i = 0; i < persisted_context_count && count < limit; ++i) {
            if (persisted_context[i].directory && strcmp(persisted_context[i].directory, cwd) == 0)
                history_try_append(items, &count, limit, slots, mask, persisted_context[i].line, query, picker_search);
        }
    }
    if (scope == HISTORY_ALL && count < limit) {
        const char *const *shared = NULL;
        size_t shared_count = binit_ed_shared_history_lines(&shared);
        for (size_t i = shared_count; i-- > 0 && count < limit;) {
            history_try_append(items, &count, limit, slots, mask, shared[i], query, picker_search);
        }
    }
    return count;
}

void binit_ed_refresh_history_results(struct binit_context *ctx, bool scope_changed)
{
    if (!ctx->history_items) return;
    struct binit_menu *menu = &ctx->menu;
    if (!scope_changed && !ctx->history_truncated &&
        strncmp(menu->query, ctx->history_basis, strlen(ctx->history_basis)) == 0) return;
    size_t choice = binit_menu_choice(menu);
    const char *selected = choice ? menu->values[choice - 1] : NULL;
    bool full_search = ctx->history_scope == HISTORY_ALL;
    size_t count = history_collect(ctx->history_items, BINIT_HISTORY_RESULTS, menu->query, ctx->history_scope, true);
    memcpy(ctx->history_basis, menu->query, sizeof ctx->history_basis);
    ctx->history_truncated = full_search && count == BINIT_HISTORY_RESULTS && history_length > BINIT_HISTORY_RESULTS;
    menu->total = menu->count = count;
    menu->selected = 0;
    for (size_t i = 0; i < count; ++i) {
        menu->visible[i] = i;
        if (ctx->history_items[i] == selected) menu->selected = i;
    }
}

int binit_ed_history_action(WORD_LIST *args)
{
    if (!args || !args->next || !args->next->next) return EX_USAGE;
    const char *action = args->word->word;
    const char *first = args->next->word->word;
    const char *second = args->next->next->word->word;
    if (args->next->next->next) return EX_USAGE;
    if (strcmp(action, "record") == 0) {
        if (strlen(first) > 3 || !*first || strspn(first, "0123456789") != strlen(first) || atoi(first) > 255)
            return EX_USAGE;
        history_record(first, second, 0);
        return EXECUTION_SUCCESS;
    }
    enum binit_history_scope scope;
    if (strcmp(action, "list") != 0 || !parse_history_scope(second, &scope) || strlen(first) >= BINIT_QUERY_SIZE)
        return EX_USAGE;
    const char *items[BINIT_HISTORY_RESULTS];
    size_t count = history_collect(items, BINIT_HISTORY_RESULTS, first, scope, scope == HISTORY_ALL);
    for (size_t i = 0; i < count; ++i) {
        const struct binit_history_context_entry *entry = binit_ed_history_context_for(items[i]);
        if (history_context_enabled) {
            if (entry) {
                char path[4097];
                binit_text(path, sizeof path, entry->directory, 4096);
                printf("%jd\t%d\t%s\t", (intmax_t)entry->time, entry->status, path);
            } else {
                fputs("-\t-\t-\t", stdout);
            }
        }
        puts(items[i]);
    }
    return count ? EXECUTION_SUCCESS : EXECUTION_FAILURE;
}

void binit_ed_history_clear(void)
{
    if (!binit_ed_history_painted() || !rl_outstream) return;
    struct binit_layout layout;
    int rows, columns;
    if (!RL_ISSTATE(RL_STATE_DONE) && binit_ed_current_layout(&layout, &rows, &columns)) {
        int row = layout.cursor.row;
        binit_ed_move_to(&row, layout.end.row, layout.end.column);
        fputs("\033[J", rl_outstream);
        binit_ed_move_to(&row, layout.cursor.row, layout.cursor.column);
        fflush(rl_outstream);
        binit_ed_set_suggestion_visible(false);
    }
    binit_ed_set_history_painted(false);
}

size_t binit_ed_history_panel(const char **items, const struct binit_layout *layout,
                              int rows, int columns, bool searching)
{
    history_matches = 0;
    if (!history_enabled || !history_live || binit_ed_active || searching || get_current_prompt_level() != 1 ||
        !rl_instream || !isatty(fileno(rl_outstream)) || !isatty(fileno(rl_instream)) || rl_executing_macro) return 0;
    bool can_focus = false;
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = history_tabs[i].map;
        if (history_tabs[i].owned && map == rl_get_keymap() && map['\t'].type == ISFUNC &&
            map['\t'].function == binit_ed_history_tab)
            can_focus = true;
    }
    if (!can_focus) return 0;
    if (strcmp(history_line, rl_line_buffer) != 0) {
        memcpy(history_line, rl_line_buffer, (size_t)rl_end + 1);
        history_dismissed = false;
    }
    if (!rl_end || history_dismissed || rows < 5 || columns < 20) return 0;
    size_t count = history_collect(items, 5, rl_line_buffer, history_scope, false);
    if (layout->end.row + 2 + (int)count > rows) return 0;
    history_matches = count;
    return count;
}

void binit_ed_history_draw(const char **items, size_t count, int columns, int *row)
{
    char text[4097];
    bool color = binit_ed_panel_color();
    binit_text(text, sizeof text, "history", columns - 1);
    if (color) fprintf(rl_outstream, "\r\n\033[2K\033[1;36m%s\033[0m", text);
    else fprintf(rl_outstream, "\r\n\033[2K%s", text);
    for (size_t i = 0; i < count; ++i) {
        binit_text(text, sizeof text, items[i], columns - 3);
        fputs("\r\n\033[2K  ", rl_outstream);
        binit_ed_write_highlighted(text, rl_line_buffer, history_method, NULL, color);
    }
    if (binit_ed_history_painted()) fputs("\033[J", rl_outstream);
    *row += (int)count + 1;
    binit_ed_set_history_painted(true);
}

static int history_pick(bool search)
{
    if (!history_enabled || !interactive_shell || executing_builtin || running_trap || parse_and_execute_level ||
        get_current_prompt_level() != 1 || binit_ed_active || !rl_line_buffer || rl_end > 4096) return 0;
    const char *items[BINIT_HISTORY_RESULTS];
    bool full_search = search && history_scope == HISTORY_ALL;
    bool history_cycling = search && history_context_enabled;
    size_t count = history_collect(items, BINIT_HISTORY_RESULTS, search ? "" : rl_line_buffer, history_scope, search);
    if (!count && !history_cycling) return 0;
    binit_ed_history_clear();
    struct binit_context *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return 0;
    ctx->line = strdup(rl_line_buffer);
    if (!ctx->line || binit_menu_init(&ctx->menu, items, count) != 0) {free(ctx->line); free(ctx); return 0;}
    ctx->point = rl_point;
    ctx->mark = rl_mark;
    ctx->display = rl_completion_display_matches_hook;
    ctx->last = rl_last_func;
    ctx->event = rl_event_hook;
    ctx->query_items = rl_completion_query_items;
    ctx->show_all = binit_ed_rl_option("show-all-if-ambiguous");
    ctx->prefix_first = binit_ed_rl_option("menu-complete-display-prefix");
    ctx->history = true;
    ctx->history_scope = history_scope;
    ctx->history_cycling = history_cycling;
    ctx->history_truncated = full_search && count == BINIT_HISTORY_RESULTS && history_length > BINIT_HISTORY_RESULTS;
    if (history_cycling && count < BINIT_HISTORY_RESULTS) {
        size_t *visible = realloc(ctx->menu.visible, BINIT_HISTORY_RESULTS * sizeof *visible);
        if (!visible) {binit_menu_free(&ctx->menu); free(ctx->line); free(ctx); return 0;}
        ctx->menu.visible = visible;
    }
    if (history_cycling || ctx->history_truncated) {
        ctx->history_items = items;
    }
    ctx->menu.match = history_method;
    ctx->filtering = search;
    binit_ed_active = ctx;
    begin_unwind_frame("binit-history");
    add_unwind_protect(binit_ed_completion_cleanup, ctx);
    int selected = binit_ed_picker(ctx);
    if (selected < 0) binit_ed_replay_input(ctx, NULL, 0);
    rl_point = ctx->point;
    rl_mark = ctx->mark;
    if (selected > 0 && (size_t)selected <= ctx->menu.total) {
        rl_replace_line(items[(size_t)selected - 1], 0);
        rl_point = rl_end;
    }
    history_dismissed = true;
    snprintf(history_line, sizeof history_line, "%s", rl_line_buffer);
    run_unwind_frame("binit-history");
    rl_redisplay();
    return selected < 0 ? 0 : 1;
}

int binit_ed_history_tab(int n, int key)
{
    if (!history_dismissed && history_matches && history_pick(false)) return 0;
    return binit_ed_delegate_binding(history_tabs, 2, n, key, rl_complete);
}

int binit_ed_history_search(int n, int key)
{
    if (history_pick(true)) return 0;
    return binit_ed_delegate_binding(history_searches, 2, n, key, rl_reverse_search_history);
}

int binit_ed_enable_history(bool live)
{
    if (history_enabled && history_live == live) return EXECUTION_SUCCESS;
    if (history_enabled) binit_ed_disable_history();
    if (!binit_ed_suggestions_enabled()) {
        if (binit_ed_enable_suggestions() != EXECUTION_SUCCESS) return EXECUTION_FAILURE;
        history_owns_suggestions = true;
    }
    const char *names[] = {"emacs-standard", "vi-insert"};
    for (size_t i = 0; i < 2; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        if (!map) continue;
        rl_command_func_t *tab = map['\t'].function;
        if (live && map['\t'].type == ISFUNC &&
            (tab == binit_ed_native_complete || tab == rl_complete || tab == rl_menu_complete || tab == rl_backward_menu_complete))
            binit_ed_bind_key(&history_tabs[i], map, '\t', tab, binit_ed_history_tab);
        if (map[18].type == ISFUNC && map[18].function == rl_reverse_search_history)
            binit_ed_bind_key(&history_searches[i], map, 18, map[18].function, binit_ed_history_search);
    }
    history_enabled = true;
    history_live = live;
    return EXECUTION_SUCCESS;
}

void binit_ed_disable_history(void)
{
    binit_ed_history_input_hook_update(false);
    binit_ed_history_clear();
    history_enabled = false;
    history_live = false;
    history_matches = 0;
    history_line[0] = '\0';
    for (size_t i = 0; i < 2; ++i) {
        binit_ed_unbind_key(&history_tabs[i], '\t', binit_ed_history_tab);
        binit_ed_unbind_key(&history_searches[i], 18, binit_ed_history_search);
    }
    if (history_owns_suggestions) {history_owns_suggestions = false; binit_ed_disable_suggestions();}
    else if (!binit_ed_suggestions_enabled() && !binit_ed_highlighting_enabled()) binit_ed_remove_editor_display();
    binit_ed_deprep_release();
}

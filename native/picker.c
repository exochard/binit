#include "editor_internal.h"

static bool keys_shown;
/* Set while the picker waits for a new key; the reads inside an escape sequence never watch the lookup. */
static bool reply_watched;

static int escape_time(void)
{
    const char *value = get_string_value("BINIT_ESCAPE_MS");
    intmax_t milliseconds_value;
    if (value && *value && legal_number(value, &milliseconds_value) && milliseconds_value >= 0 && milliseconds_value <= 1000)
        return (int)milliseconds_value;
    return 10;
}

static int timed_getc(FILE *stream)
{
    struct pollfd fds[2] = {{.fd = fileno(stream), .events = POLLIN}, {.fd = -1, .events = POLLIN}};
    int timeout = binit_ed_active && binit_ed_active->escape_wait ? escape_time() : 50;
    if (binit_ed_active && binit_ed_active->input_deadline) {
        long now = binit_ed_milliseconds();
        if (!now || now >= binit_ed_active->input_deadline) return READERR;
        long remaining = binit_ed_active->input_deadline - now;
        if (remaining < timeout) timeout = (int)remaining;
    } else if (reply_watched && binit_ed_active && binit_ed_active->describing && !binit_ed_active->escape_wait) {
        fds[1].fd = binit_path_worker_fd(BINIT_PATH_OPTIONS);
    }
    int ready = poll(fds, 2, timeout);
    if (ready <= 0) {
        if (binit_ed_active) binit_ed_active->interrupted = ready < 0 && errno == EINTR;
        return READERR;
    }
    /* Only the lookup's reply is waiting: the caller applies it and repaints. */
    if (!fds[0].revents) return READERR;
    rl_getc_func_t *reader = binit_ed_active ? binit_ed_active->input_getc : NULL;
    return reader ? reader(stream) : rl_getc(stream);
}

static int read_timed(struct binit_context *ctx)
{
    ctx->input_getc = rl_getc_function;
    ctx->input_event = rl_event_hook;
    ctx->transient_input = true;
    ctx->interrupted = false;
    rl_getc_function = timed_getc;
    rl_event_hook = NULL;
    int key = rl_read_key();
    rl_getc_function = ctx->input_getc;
    rl_event_hook = ctx->input_event;
    ctx->transient_input = false;
    if ((ctx->interrupted || interrupt_state || terminating_signal) && rl_signal_event_hook) (*rl_signal_event_hook)();
    return key;
}

static bool position_reply(const char *text, size_t length, int *row, int *column)
{
    if (length < 6 || text[0] != 27 || text[1] != '[' || text[length - 1] != 'R') return false;
    int values[2] = {0};
    size_t i = 2;
    for (size_t field = 0; field < 2; ++field) {
        size_t digits = 0;
        while (i < length && text[i] >= '0' && text[i] <= '9') {
            if (++digits > 5) return false;
            values[field] = values[field] * 10 + text[i++] - '0';
        }
        if (digits == 0 || values[field] == 0 || values[field] > 65535) return false;
        if (i >= length || text[i] != (field == 0 ? ';' : 'R')) return false;
        ++i;
    }
    if (i != length) return false;
    *row = values[0];
    *column = values[1];
    return true;
}

static bool cursor_position(struct binit_context *ctx, int *row, int *column)
{
    char reply[32] = {0};
    size_t length = 0;
    long now = binit_ed_milliseconds();
    if (!now) return false;
    ctx->input_deadline = now + 120;
    fputs("\033[6n", rl_outstream);
    fflush(rl_outstream);
    bool valid = false;
    while ((now = binit_ed_milliseconds()) > 0 && now < ctx->input_deadline && ctx->input_count + length < BINIT_INPUT_LIMIT - 8) {
        int key = read_timed(ctx);
        if (key < 0) {
            if (key == READERR && !ctx->interrupted && !interrupt_state && !terminating_signal) continue;
            break;
        }
        if (key == 27 && length) {
            for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
            length = 0;
        }
        if (length == 0 && key != 27) ctx->input[ctx->input_count++] = key;
        else {
            reply[length++] = (char)key;
            if (position_reply(reply, length, row, column)) {valid = true; length = 0; break;}
            if (length == sizeof reply || (length == 2 && key != '[') ||
                (length > 2 && (key < '0' || key > '9') && key != ';')) {
                for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
                length = 0;
            }
        }
    }
    ctx->input_deadline = 0;
    for (size_t i = 0; i < length; ++i) ctx->input[ctx->input_count++] = (unsigned char)reply[i];
    return valid;
}

static void move_cursor(int row, int column)
{
    fprintf(rl_outstream, "\033[%d;%dH", row, column);
}

bool binit_ed_path_like(const struct binit_context *ctx, const char *value)
{
    return !ctx->filenames && (value[0] == '/' || (value[0] == '~' && (value[1] == '/' || !value[1])));
}

const char *binit_ed_label(const struct binit_context *ctx, const char *value)
{
    if (!ctx->filenames) return value;
    const char *slash = strrchr(value, '/');
    return slash && slash[1] ? slash + 1 : value;
}

void binit_ed_restore_typed_line(struct binit_context *ctx)
{
    if (!ctx->typed_line) return;
    rl_replace_line(ctx->typed_line, 0);
    rl_point = ctx->typed_point;
    free(ctx->line);
    ctx->line = ctx->typed_line;
    ctx->point = ctx->typed_point;
    ctx->typed_line = NULL;
}

enum file_kind { KIND_FILE = 1, KIND_DIRECTORY, KIND_LINK, KIND_EXECUTABLE, KIND_OTHER, KIND_MISSING };

static enum file_kind file_kind(struct binit_context *ctx, size_t index)
{
    if (!ctx->filenames) return KIND_FILE;
    if (!ctx->kinds) ctx->kinds = calloc(ctx->menu.total, 1);
    if (ctx->kinds && ctx->kinds[index]) return (enum file_kind)ctx->kinds[index];
    const char *value = ctx->menu.values[index];
    char *path = *value == '~' ? tilde_expand(value) : NULL;
    struct stat link, target;
    enum file_kind kind = KIND_MISSING;
    if (lstat(path ? path : value, &link) == 0) {
        bool resolved = stat(path ? path : value, &target) == 0;
        if (resolved && S_ISDIR(target.st_mode)) kind = KIND_DIRECTORY;
        else if (S_ISLNK(link.st_mode)) kind = KIND_LINK;
        else if (S_ISREG(link.st_mode) && (link.st_mode & 0111)) kind = KIND_EXECUTABLE;
        else if (S_ISREG(link.st_mode)) kind = KIND_FILE;
        else kind = KIND_OTHER;
    }
    free(path);
    if (ctx->kinds) ctx->kinds[index] = (unsigned char)kind;
    return kind;
}

static bool ls_color(const char *key, const char *name, char *style, size_t size)
{
    const char *colors = get_string_value("LS_COLORS");
    if (!colors || !*colors) return false;
    const char *extension = name ? strrchr(name, '.') : NULL;
    size_t key_length = key ? strlen(key) : 0;
    for (const char *entry = colors; *entry;) {
        size_t length = strcspn(entry, ":");
        const char *equals = memchr(entry, '=', length);
        if (equals) {
            size_t name_length = (size_t)(equals - entry), value_length = length - name_length - 1u;
            bool wanted = (key && name_length == key_length && !memcmp(entry, key, key_length)) ||
                (extension && name_length > 1 && entry[0] == '*' && name_length - 1u == strlen(extension) &&
                 !strncasecmp(entry + 1, extension, name_length - 1u));
            if (wanted && value_length && value_length < size && strspn(equals + 1, "0123456789;") >= value_length) {
                memcpy(style, equals + 1, value_length);
                style[value_length] = '\0';
                return true;
            }
        }
        entry += length + (entry[length] ? 1 : 0);
    }
    return false;
}

static const char *kind_style(enum file_kind kind, const char *name, char *style, size_t size)
{
    static const char *const keys[] = {[KIND_DIRECTORY] = "di", [KIND_LINK] = "ln", [KIND_EXECUTABLE] = "ex"};
    static const char *const defaults[] = {[KIND_DIRECTORY] = "1;34", [KIND_LINK] = "1;36", [KIND_EXECUTABLE] = "1;32"};
    if (kind == KIND_FILE && ls_color(NULL, name, style, size)) return style;
    if (kind != KIND_DIRECTORY && kind != KIND_LINK && kind != KIND_EXECUTABLE) return NULL;
    if (ls_color(keys[kind], NULL, style, size)) return style;
    return defaults[kind];
}

void binit_ed_clear_panel(struct binit_context *ctx)
{
    if (!ctx->painted) return;
    int rows, columns;
    binit_ed_terminal_size(&rows, &columns);
    (void)columns;
    for (int i = 1; i <= ctx->height && ctx->row + i <= rows; ++i) {
        move_cursor(ctx->row + i, 1);
        fputs("\033[0m\033[2K", rl_outstream);
    }
    move_cursor(ctx->row, ctx->column);
    fflush(rl_outstream);
    ctx->painted = false;
}

void binit_ed_write_highlighted(const char *text, const char *query, enum binit_match match,
                                const char *base_sgr, bool color)
{
    if (!color) {
        fputs(text, rl_outstream);
        return;
    }
    unsigned char mask[2048];
    size_t length = strnlen(text, sizeof mask);
    bool has_match = query && *query && binit_match_mask(text, query, match, mask, length);
    if (!has_match) {
        if (base_sgr && *base_sgr) fprintf(rl_outstream, "\033[%sm%s\033[0m", base_sgr, text);
        else fputs(text, rl_outstream);
        return;
    }
    size_t i = 0;
    while (i < length) {
        unsigned char hit = mask[i];
        size_t next = i + 1;
        while (next < length && mask[next] == hit) ++next;
        if (hit) {
            fputs("\033[1;33m", rl_outstream);
            fwrite(text + i, 1, next - i, rl_outstream);
            fputs("\033[0m", rl_outstream);
        } else if (base_sgr && *base_sgr) {
            fprintf(rl_outstream, "\033[%sm", base_sgr);
            fwrite(text + i, 1, next - i, rl_outstream);
            fputs("\033[0m", rl_outstream);
        } else {
            fwrite(text + i, 1, next - i, rl_outstream);
        }
        i = next;
    }
    if (text[length]) fputs(text + length, rl_outstream);
}

static void paint_menu(struct binit_context *ctx)
{
    char text[2048];
    bool color = binit_ed_panel_color();
    time_t now = ctx->history ? time(NULL) : 0;
    const char *home = ctx->history ? get_string_value("HOME") : NULL;
    size_t selected = ctx->menu.count ? ctx->menu.selected + 1 : 0;
    size_t page_size = (size_t)ctx->list_rows * (size_t)ctx->cells;
    size_t first = ctx->menu.count ? ctx->menu.selected / page_size * page_size : 0;
    for (int row = 0; row < ctx->list_rows; ++row) {
        move_cursor(ctx->row + 1 + row, 1);
        fputs("\033[2K", rl_outstream);
        if (row == 0 && ctx->menu.count == 0) {
            fputs(color ? "\033[2m  no matches\033[0m" : "  no matches", rl_outstream);
        }
        for (int column = 0; column < ctx->cells; ++column) {
            size_t item = first + (size_t)(row * ctx->cells + column);
            if (item >= ctx->menu.count) break;
            if (column) move_cursor(ctx->row + 1 + row, column * ctx->cell_width + 1);
            const char *value = ctx->menu.values[ctx->menu.visible[item]];
            bool chosen = item == ctx->menu.selected;
            if (ctx->history) {
                const struct binit_history_context_entry *entry = binit_ed_history_context_for(value);
                time_t when = entry ? entry->time : binit_ed_history_time_for(value);
                char rel[32] = "", exit_buf[24] = "", dur_buf[32] = "";
                size_t rel_len = binit_relative_time(rel, sizeof rel, now, when);
                size_t exit_len = 0;
                int exit_cols = 0;
                if (entry && entry->status != 0) {
                    int n = snprintf(exit_buf, sizeof exit_buf, "%d", entry->status);
                    if (n > 0) {
                        exit_len = (size_t)n;
                        exit_cols = 2 + n;
                    }
                }
                size_t dur_len = entry ? binit_duration_ms(dur_buf, sizeof dur_buf, entry->duration_ms) : 0;
                int meta_cols = 0;
                if (rel_len) meta_cols += (int)rel_len;
                if (exit_len) meta_cols += (meta_cols ? 2 : 0) + exit_cols;
                if (dur_len) meta_cols += (meta_cols ? 2 : 0) + (int)dur_len;
                bool show_meta = meta_cols > 0 && ctx->columns >= 44 && ctx->cell_width >= meta_cols + 20;
                int limit = show_meta ? ctx->cell_width - 3 - meta_cols - 2 : ctx->cell_width - 3;
                int width = binit_text(text, sizeof text, value, limit);
                if (chosen) fputs(color ? "\033[36m\xe2\x96\xb8\033[0m " : "\xe2\x96\xb8 ", rl_outstream);
                else fputs("  ", rl_outstream);
                binit_ed_write_highlighted(text, ctx->menu.query, ctx->menu.match, chosen ? "1" : NULL, color);
                if (show_meta) {
                    int pad = ctx->cell_width - 2 - width - meta_cols;
                    if (pad < 2) pad = 2;
                    fprintf(rl_outstream, "%*s", pad, "");
                    bool need_sep = false;
                    if (rel_len) {
                        if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", rel);
                        else fputs(rel, rl_outstream);
                        need_sep = true;
                    }
                    if (exit_len) {
                        if (need_sep) fputs("  ", rl_outstream);
                        if (color) fprintf(rl_outstream, "\033[31m\xe2\x9c\x97 %s\033[0m", exit_buf);
                        else fprintf(rl_outstream, "\xe2\x9c\x97 %s", exit_buf);
                        need_sep = true;
                    }
                    if (dur_len) {
                        if (need_sep) fputs("  ", rl_outstream);
                        if (color) fprintf(rl_outstream, "\033[33m%s\033[0m", dur_buf);
                        else fputs(dur_buf, rl_outstream);
                    }
                }
            } else {
                enum file_kind kind = file_kind(ctx, ctx->menu.visible[item]);
                bool slash = kind == KIND_DIRECTORY && value[0] && value[strlen(value) - 1] != '/';
                if (binit_ed_path_like(ctx, value)) binit_short_path(text, sizeof text, value, NULL, ctx->cell_width - 3);
                else binit_text(text, sizeof text, binit_ed_label(ctx, value), ctx->cell_width - 3 - slash);
                if (chosen) fputs(color ? "\033[36m\xe2\x96\xb8\033[0m " : "\xe2\x96\xb8 ", rl_outstream);
                else fputs("  ", rl_outstream);
                char style[32];
                const char *typed = kind_style(kind, binit_ed_label(ctx, value), style, sizeof style);
                const char *description = ctx->descriptions ? ctx->descriptions[ctx->menu.visible[item]] : NULL;
                int written = description ? binit_text(text, sizeof text, binit_ed_label(ctx, value), ctx->cell_width / 2) : 0;
                int name_width = written > ctx->description_column ? written : ctx->description_column;
                binit_ed_write_highlighted(text, ctx->menu.query, ctx->menu.match, chosen ? "1;36" : typed, color);
                if (slash) fputs(color && !chosen && typed ? "\033[2m/\033[0m" : "/", rl_outstream);
                if (description) {
                    char about[1024];
                    int room = ctx->cell_width - 3 - name_width - 2;
                    if (room > 8) {
                        binit_text(about, sizeof about, description, room);
                        fprintf(rl_outstream, "%*s", name_width - written + 2, "");
                        if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", about);
                        else fputs(about, rl_outstream);
                    }
                }
            }
        }
    }
    move_cursor(ctx->row + ctx->list_rows + 1, 1);
    fputs("\033[2K", rl_outstream);
    int limit = ctx->columns - 1;
    if (ctx->delete_pending) {
        binit_text(text, sizeof text, "delete entry? y delete  esc cancel", limit);
        if (color) fprintf(rl_outstream, "\033[33m%s\033[0m", text);
        else fputs(text, rl_outstream);
    } else {
        char query[sizeof ctx->menu.query * 6] = "";
        bool queried = ctx->history ? ctx->filtering : ctx->filtering || ctx->menu.query[0];
        static const char *const scopes[] = {"all", "directory", "session"};
        static const char *const narrow_scopes[] = {"all", "cwd", "shell"};
        bool narrow = ctx->history_cycling && ctx->columns < 44;
        const char *heading = narrow ? "" : "history";
        const char *scope = ctx->history_cycling ? (narrow ? narrow_scopes : scopes)[ctx->history_scope] : "";
        int query_width = ctx->columns / 2;
        if (ctx->history_cycling) {
            int head_w = *heading ? (int)strlen(heading) + 2 : 0;
            int scope_w = *scope ? (int)strlen(scope) + 2 : 0;
            int room = ctx->columns - head_w - scope_w - 13;
            if (room < query_width) query_width = room;
        }
        int qcols = queried ? binit_text(query, sizeof query, ctx->menu.query, query_width) : 0;
        char count_buf[48];
        int count_cols = snprintf(count_buf, sizeof count_buf, "%zu/%zu", selected, ctx->menu.count);
        if (count_cols < 0) count_cols = 0;
        int col = 0;
        if (ctx->history) {
            if (*heading && col + (int)strlen(heading) <= limit) {
                if (color) fprintf(rl_outstream, "\033[1;36m%s\033[0m", heading);
                else fputs(heading, rl_outstream);
                col += (int)strlen(heading);
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
            if (*scope && col + (int)strlen(scope) <= limit) {
                if (color) fprintf(rl_outstream, "\033[36m%s\033[0m", scope);
                else fputs(scope, rl_outstream);
                col += (int)strlen(scope);
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
            if (queried && col + qcols + 1 <= limit) {
                if (qcols > 0) {
                    if (color) fprintf(rl_outstream, "\033[1m%s\033[0m", query);
                    else fputs(query, rl_outstream);
                    col += qcols;
                }
                if (color) fputs("\033[36m\xe2\x96\x8f\033[0m", rl_outstream);
                else fputs("\xe2\x96\x8f", rl_outstream);
                col += 1;
                if (col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
            }
        } else {
            char word_buf[128] = "";
            int word_cols = *ctx->word ? binit_text(word_buf, sizeof word_buf, ctx->word, limit / 2) : 0;
            if (word_cols > 0 && col + word_cols <= limit) {
                if (color) fprintf(rl_outstream, "\033[1;36m%s\033[0m", word_buf);
                else fputs(word_buf, rl_outstream);
                col += word_cols;
            }
            if (queried) {
                if (word_cols > 0 && col + 1 <= limit) {fputc(' ', rl_outstream); col += 1;}
                if (col + 1 + qcols <= limit) {
                    if (color) fprintf(rl_outstream, "\033[2m/\033[0;1;33m%s\033[0m", query);
                    else fprintf(rl_outstream, "/%s", query);
                    col += 1 + qcols;
                }
            }
            if ((word_cols > 0 || queried) && col + 2 <= limit) {fputs("  ", rl_outstream); col += 2;}
        }
        if (col + count_cols <= limit) {
            if (color) fprintf(rl_outstream, "\033[2m%s\033[0m", count_buf);
            else fputs(count_buf, rl_outstream);
            col += count_cols;
        }
        if (ctx->describing && col + 12 <= limit) {
            if (color) fputs("  \033[2mdescribing\033[0m", rl_outstream);
            else fputs("  describing", rl_outstream);
            col += 12;
        }
        bool help = !(ctx->filtering && ctx->menu.query[0]) && !keys_shown;
        int help_reserve = help ? 8 : 0;
        size_t choice = binit_menu_choice(&ctx->menu);
        if (ctx->history && binit_ed_history_context_enabled() && choice) {
            const struct binit_history_context_entry *entry = binit_ed_history_context_for(ctx->menu.values[choice - 1]);
            if (entry && entry->directory && *entry->directory) {
                int avail = limit - col - 2 - help_reserve;
                if (avail >= 8) {
                    char dir_buf[256];
                    int dir_cols = binit_short_path(dir_buf, sizeof dir_buf, entry->directory, home, avail);
                    if (dir_cols > 0) {
                        if (color) fprintf(rl_outstream, "  \033[2m%s\033[0m", dir_buf);
                        else fprintf(rl_outstream, "  %s", dir_buf);
                        col += 2 + dir_cols;
                    }
                }
            }
        }
        if (help && col + 8 <= limit) {
            if (color) fputs("  \033[2m? keys\033[0m", rl_outstream);
            else fputs("  ? keys", rl_outstream);
        }
    }
    if (keys_shown) {
        static const char *const history_browse[] = {"jk move  / search  enter insert  esc close", "/ search  esc close"};
        static const char *const history_search[] = {"enter insert  esc browse", "esc browse"};
        static const char *const scoped_browse[] = {"ctrl-t scope  jk move  / search  enter insert  esc close", "ctrl-t scope  / search"};
        static const char *const scoped_search[] = {"ctrl-t scope  enter insert  esc browse", "ctrl-t scope"};
        static const char *const menu_browse[] = {"tab next  hjkl move  / filter  enter insert  esc close",
                                                  "tab next  / filter  esc close", "/ filter  esc close"};
        static const char *const files_browse[] = {"tab next  hjkl move  ctrl-o dir  / filter  enter insert  esc close",
                                                   "tab next  ctrl-o dir  / filter  esc close", "/ filter  esc close"};
        static const char *const menu_filter[] = {"enter insert  esc close", "esc close"};
        static const char *const glob_browse[] = {"tab next  hjkl move  * all  / filter  enter insert  esc close",
                                                  "* all  / filter  esc close", "* all  esc close"};
        const char *const *tiers = ctx->history_cycling ? (ctx->filtering ? scoped_search : scoped_browse) :
                                   ctx->history ? (ctx->filtering ? history_search : history_browse) :
                                   ctx->filtering ? menu_filter : ctx->glob ? glob_browse :
                                   ctx->filenames ? files_browse : menu_browse;
        size_t count = tiers == menu_browse || tiers == files_browse || tiers == glob_browse ? 3 : 2;
        const char *keys = tiers[count - 1];
        for (size_t i = 0; i < count; ++i)
            if (strlen(tiers[i]) <= (size_t)ctx->columns - 1) {keys = tiers[i]; break;}
        binit_text(text, sizeof text, keys, ctx->columns - 1);
        move_cursor(ctx->row + ctx->list_rows + 2, 1);
        if (color) fprintf(rl_outstream, "\033[2K\033[2m%s\033[0m", text);
        else fprintf(rl_outstream, "\033[2K%s", text);
    }
    move_cursor(ctx->row, ctx->column);
    fflush(rl_outstream);
}

static int menu_event(void)
{
    if (binit_ed_active) {
        int rows, columns;
        binit_ed_terminal_size(&rows, &columns);
        if (rows != binit_ed_active->rows || columns != binit_ed_active->columns) {
            binit_ed_active->resized = true;
        }
    }
    return 0;
}

static int input_key(struct binit_context *ctx, bool timed)
{
    if (ctx->input_index < ctx->input_count) return ctx->input[ctx->input_index++];
    for (;;) {
        reply_watched = !timed;
        int key = read_timed(ctx);
        reply_watched = false;
        if (key != READERR || timed) return key;
        menu_event();
        if (ctx->resized || !(ctx->history ? binit_ed_history_enabled() : binit_ed_menu_enabled())) return 27;
        if (!ctx->history && ctx->describing && binit_ed_describe_poll(ctx)) return KEY_REFRESH;
    }
}

static int read_key(struct binit_context *ctx)
{
    int key = input_key(ctx, false);
    ctx->sequence_length = 0;
    if (key != 27) return key;
    if (ctx->resized) return key;
    ctx->sequence[ctx->sequence_length++] = 27;
    for (size_t i = 1; i < sizeof ctx->sequence; ++i) {
        ctx->escape_wait = i == 1;
        int next = input_key(ctx, true);
        ctx->escape_wait = false;
        if (next < 0) {
            ctx->bare_escape = ctx->sequence_length == 1;
            return ctx->bare_escape ? 27 : KEY_REPLAY;
        }
        ctx->sequence[ctx->sequence_length++] = (char)next;
        if (i == 1 && next != '[' && next != 'O') return KEY_REPLAY;
        if (i < 2 || next < '@' || next > '~') continue;
        if (i == 2) {
            if (next == 'A') return KEY_UP;
            if (next == 'B') return KEY_DOWN;
            if (next == 'C') return KEY_RIGHT;
            if (next == 'D') return KEY_LEFT;
            if (next == 'Z') return KEY_BACKWARD;
            if (next == 'H') return KEY_HOME;
            if (next == 'F') return KEY_END;
        }
        if (i == 3 && next == '~') {
            if (ctx->sequence[2] == '1' || ctx->sequence[2] == '7') return KEY_HOME;
            if (ctx->sequence[2] == '4' || ctx->sequence[2] == '8') return KEY_END;
            if (ctx->sequence[2] == '5') return KEY_PAGE_UP;
            if (ctx->sequence[2] == '6') return KEY_PAGE_DOWN;
        }
        return KEY_REPLAY;
    }
    return KEY_REPLAY;
}

void binit_ed_replay_input(struct binit_context *ctx, const char *prefix, size_t length)
{
    size_t remaining = ctx->input_count - ctx->input_index;
    char *macro = xmalloc(length + remaining + 1);
    size_t used = 0;
    for (size_t i = 0; i < length; ++i) if (prefix[i]) macro[used++] = prefix[i];
    for (size_t i = ctx->input_index; i < ctx->input_count; ++i) {
        if (ctx->input[i] > 0 && ctx->input[i] <= 255) macro[used++] = (char)ctx->input[i];
    }
    macro[used] = '\0';
    ctx->input_index = ctx->input_count;
    if (used) rl_push_macro_input(macro);
    else free(macro);
}

static void reserve_panel(struct binit_context *ctx)
{
    ctx->height = ctx->list_rows + 1 + keys_shown;
    int scroll = ctx->row + ctx->height - ctx->rows;
    if (scroll > 0) {
        move_cursor(ctx->rows, 1);
        for (int i = 0; i < scroll; ++i) fputc('\n', rl_outstream);
        ctx->row -= scroll;
    }
    ctx->painted = true;
}

int binit_ed_picker(struct binit_context *ctx)
{
    rl_point = rl_end;
    if (rl_redisplay_function == binit_ed_redisplay) binit_ed_redisplay();
    else rl_redisplay();
    binit_ed_terminal_size(&ctx->rows, &ctx->columns);
    if ((!ctx->menu.total && !ctx->history_cycling) || ctx->rows < 4 || ctx->columns < 20 ||
        !cursor_position(ctx, &ctx->row, &ctx->column) ||
        ctx->row > ctx->rows || ctx->column > ctx->columns) {
        if (!ctx->history) binit_ed_set_terminal_support(-1);
        return -1;
    }
    if (!ctx->history) binit_ed_set_terminal_support(1);
    char text[2048];
    int longest = 0;
    size_t widths[61] = {0};
    /* A lookup in flight lays the menu out for its descriptions, so their arrival keeps the panel's shape. */
    bool described = ctx->descriptions || ctx->describing;
    for (size_t i = 0; !ctx->history && i < ctx->menu.total; ++i) {
        const char *value = ctx->menu.values[i];
        int width = binit_text(text, sizeof text, binit_ed_label(ctx, value),
                               binit_ed_path_like(ctx, value) || described ? 60 : 32) +
                    ctx->filenames;
        if (width > longest) longest = width;
        ++widths[width < 60 ? width : 60];
    }
    int typical = 0;
    for (size_t seen = 0; typical < 60 && (seen += widths[typical]) * 10u < ctx->menu.total * 9u;) ++typical;
    int cell = ctx->history || described ? ctx->columns - 2 : longest + 3;
    if (cell < 12) cell = 12;
    ctx->cells = (ctx->columns - 2) / cell;
    if (ctx->cells < 1) ctx->cells = 1;
    if (ctx->cells > 4) ctx->cells = 4;
    if (!ctx->history && (size_t)ctx->cells > ctx->menu.total) ctx->cells = (int)ctx->menu.total;
    if (ctx->cells < 1) return -1;
    ctx->cell_width = (ctx->columns - 2) / ctx->cells < cell ? (ctx->columns - 2) / ctx->cells : cell;
    ctx->description_column = typical < ctx->cell_width / 3 ? typical : ctx->cell_width / 3;
    int rows = ctx->history_cycling ? 5 : (int)((ctx->menu.total + (size_t)ctx->cells - 1) / (size_t)ctx->cells);
    if (rows > (ctx->history ? 5 : described ? 8 : 6)) rows = ctx->history ? 5 : described ? 8 : 6;
    if (rows > ctx->rows / 3) rows = ctx->rows / 3;
    if (rows < 1) rows = 1;
    ctx->list_rows = rows;
    reserve_panel(ctx);
    int choice = 0;
    while (ctx->history ? binit_ed_history_enabled() : binit_ed_menu_enabled()) {
        paint_menu(ctx);
        int key = read_key(ctx);
        if (ctx->resized) break;
        if (key == KEY_REFRESH) continue;
        if (ctx->delete_pending) {
            ctx->delete_pending = false;
            if (key == 'y') {
                binit_ed_delete_history_line(ctx);
                break;
            }
            if (key < 0 || key == 3 || key == 7) break;
            continue;
        }
        if (key == '\r' || key == '\n') {
            choice = (int)binit_menu_choice(&ctx->menu);
            if (choice) break;
            continue;
        }
        if (key == 15 && !ctx->history && ctx->filenames) {
            size_t picked = binit_menu_choice(&ctx->menu);
            if (picked > 0 && file_kind(ctx, picked - 1) == KIND_DIRECTORY) {
                ctx->drill_down = true;
                choice = (int)picked;
                break;
            }
            continue;
        }
        if (key == 27 && ctx->history && ctx->filtering) {ctx->filtering = false; continue;}
        if (key == 27 || key == 7 || key == 4 || key < 0) break;
        if (key == 3) {raise(SIGINT); rl_check_signals(); if (rl_signal_event_hook) (*rl_signal_event_hook)(); break;}
        if (key == KEY_REPLAY) {binit_ed_replay_input(ctx, ctx->sequence, ctx->sequence_length); break;}
        if (key == '\t' || key == 14) binit_menu_move(&ctx->menu, 1);
        else if (key == KEY_BACKWARD || key == 16) binit_menu_move(&ctx->menu, -1);
        else if (key == KEY_UP || (!ctx->filtering && key == 'k')) binit_menu_grid_move(&ctx->menu, 0, -1, (size_t)ctx->cells);
        else if (key == KEY_DOWN || (!ctx->filtering && key == 'j')) binit_menu_grid_move(&ctx->menu, 0, 1, (size_t)ctx->cells);
        else if (key == KEY_LEFT || (!ctx->filtering && key == 'h')) binit_menu_grid_move(&ctx->menu, -1, 0, (size_t)ctx->cells);
        else if (key == KEY_RIGHT || (!ctx->filtering && key == 'l')) binit_menu_grid_move(&ctx->menu, 1, 0, (size_t)ctx->cells);
        else if (key == KEY_HOME) ctx->menu.selected = 0;
        else if (key == KEY_END && ctx->menu.count) ctx->menu.selected = ctx->menu.count - 1;
        else if (key == KEY_PAGE_UP) binit_menu_move(&ctx->menu, -(ptrdiff_t)ctx->list_rows * ctx->cells);
        else if (key == KEY_PAGE_DOWN) binit_menu_move(&ctx->menu, (ptrdiff_t)ctx->list_rows * ctx->cells);
        else if (key == '?' && !(ctx->filtering && ctx->menu.query[0])) {
            binit_ed_clear_panel(ctx);
            keys_shown = !keys_shown;
            reserve_panel(ctx);
        } else if (key == 20 && ctx->history_cycling) {
            ctx->history_scope = (ctx->history_scope + 1) % (HISTORY_SESSION + 1);
            binit_ed_refresh_history_results(ctx, true);
        } else if (!ctx->filtering && key == '/') ctx->filtering = true;
        else if (ctx->glob && !ctx->filtering && key == '*') {
            ctx->insert_all = true;
            break;
        }
        else if (ctx->history && binit_ed_history_delete_enabled() && !ctx->filtering && key == 'x' && ctx->menu.count)
            binit_ed_select_history_delete(ctx);
        else if (ctx->filtering && (key == 127 || key == 8)) {
            binit_menu_backspace(&ctx->menu);
            binit_ed_refresh_history_results(ctx, false);
        } else if (ctx->filtering && key == 21) {
            binit_menu_clear(&ctx->menu);
            binit_ed_refresh_history_results(ctx, false);
        } else if (key >= 32 && key <= 255 && key != 127 && (ctx->filtering || !ctx->history)) {
            ctx->filtering = true;
            if (binit_menu_append(&ctx->menu, (unsigned char)key)) binit_ed_refresh_history_results(ctx, false);
        } else if (ctx->history && key >= 32 && key <= 255 && key != 127) {
            continue;
        } else {
            char byte = (char)key;
            binit_ed_replay_input(ctx, &byte, 1);
            break;
        }
    }
    rl_event_hook = ctx->event;
    if (ctx->resized) {
        int row, column;
        if (cursor_position(ctx, &row, &column)) {
            binit_ed_terminal_size(&ctx->rows, &ctx->columns);
            if (row < ctx->rows) {move_cursor(row + 1, 1); fputs("\033[J", rl_outstream);}
            ctx->row = row;
            ctx->column = column;
            ctx->painted = false;
        }
    }
    binit_ed_clear_panel(ctx);
    binit_ed_replay_input(ctx, "", 0);
    return choice;
}

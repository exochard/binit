#ifndef BINIT_EDITOR_INTERNAL_H
#define BINIT_EDITOR_INTERNAL_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <config.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#include "builtins.h"
#include "variables.h"
#include "execute_cmd.h"
#include "common.h"
#include "shell.h"
#include "externs.h"
#include "alias.h"
#include "version.h"
#include "unwind_prot.h"
#include "xmalloc.h"
#include "quit.h"
#include <readline/readline.h>
#include <readline/history.h>
#include <readline/keymaps.h>
#include <readline/tilde.h>

#include "menu.h"
#include "effects.h"
#include "layout.h"
#include "shell_parse.h"
#include "worker.h"
#include "prompt_worker.h"
#ifdef BINIT_HIGHLIGHT
#include "highlight.h"
#endif

#define BINIT_EXPORT __attribute__((visibility("default")))
#define BINIT_INPUT_LIMIT 128
#define BINIT_FAST_POLL_US 2000
#define BINIT_HISTORY_RESULTS 1000

enum binit_key {
    KEY_UP = 256, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_BACKWARD,
    KEY_HOME, KEY_END, KEY_PAGE_UP, KEY_PAGE_DOWN, KEY_REPLAY, KEY_REFRESH
};

enum binit_history_scope {
    HISTORY_ALL,
    HISTORY_DIRECTORY,
    HISTORY_SESSION
};

enum binit_suggestion_strategy {
    SUGGEST_HISTORY = 1,
    SUGGEST_PREVIOUS,
    SUGGEST_COMPLETION,
    SUGGEST_DIRECTORY,
    SUGGEST_PATH
};

enum binit_suggestion_unit {
    SUGGEST_FULL,
    SUGGEST_WORD,
    SUGGEST_CHARACTER
};

enum binit_wait_redraw {
    WAIT_REDRAW_NONE,
    WAIT_REDRAW_EVENT,
    WAIT_REDRAW_ALWAYS
};

struct binit_context {
    char *line;
    int point, mark;
    rl_compdisp_func_t *display;
    rl_command_func_t *last;
    rl_hook_func_t *event;
    rl_getc_func_t *input_getc;
    rl_hook_func_t *input_event;
    int query_items, show_all, prefix_first;
    bool transient_input, undo, captured, painted, resized, oversized, bare_escape, interrupted, escape_wait;
    int row, column, rows, columns, height, list_rows, cells, cell_width, description_column;
    int input[BINIT_INPUT_LIMIT];
    size_t input_count, input_index;
    long input_deadline;
    char sequence[32];
    size_t sequence_length;
    struct binit_menu menu;
    bool filtering, history, filenames, delete_pending;
    bool history_cycling;
    enum binit_history_scope history_scope;
    const char **history_items;
    bool history_truncated;
    char history_basis[BINIT_QUERY_SIZE];
    char *delete_text;
    char word[64];
    unsigned char *kinds;
    char *typed_line;
    int typed_point;
    char bell_style[16];
    char **glob_matches;
    bool glob, insert_all, drill_down;
    const char **descriptions;
    size_t description_count;
    char **option_values;
    /* A description lookup in flight while the menu is open; its reply fills descriptions. */
    bool describing;
    char describe_kind;
    char describe_key[300];
    char describe_family[100];
    char **describe_names;
    const char **describe_fields;
    size_t describe_field_count;
};

struct binit_binding {
    Keymap map;
    rl_command_func_t *previous;
    bool owned;
};

struct binit_history_context_entry {
    const HIST_ENTRY *entry;
    char *line, *directory;
    time_t time;
    int status;
    long duration_ms;
};

/* Bash/Readline externs shared across modules. */
extern int running_trap;
extern int expand_aliases;
extern int volatile _rl_handling_signal __attribute__((weak));
extern int history_lines_this_session;
extern int asynchronous_notification;
extern void notify_and_cleanup(int);
/* jobs.h declares notify_and_cleanup differently across Bash versions. */
extern volatile pid_t last_asynchronous_pid;
extern int count_all_jobs(void);
extern int bash_delete_histent(int);
extern char *trap_list[];
extern char **shell_glob_filename(const char *, int);
extern char *glob_error_return;
extern int unquoted_glob_pattern_p(char *);
extern int disallow_filename_globbing;
#ifdef BINIT_HIGHLIGHT
extern int find_reserved_word(char *);
#endif

/* Active picker/completion context shared by picker, complete, history, display. */
extern struct binit_context *binit_ed_active;

/* hooks.c */
const char *binit_ed_alias_lookup(const char *word, size_t length);
const char *binit_ed_extra_precommands(void);
int binit_ed_rl_option(const char *name);
long binit_ed_milliseconds(void);
int binit_ed_timeline_clock(void);
void binit_ed_terminal_size(int *rows, int *columns);
bool binit_ed_panel_color(void);
rl_command_func_t *binit_ed_bound_function(Keymap map, const char *sequence);
void binit_ed_bind_key(struct binit_binding *binding, Keymap map, int key,
                       rl_command_func_t *current, rl_command_func_t *replacement);
void binit_ed_unbind_key(struct binit_binding *binding, int key, rl_command_func_t *replacement);
int binit_ed_delegate_binding(struct binit_binding *owned, size_t count, int n, int key,
                              rl_command_func_t *fallback);

void binit_ed_set_fast_poll_highlight(bool on);
void binit_ed_set_fast_poll_suggestion(bool on);
void binit_ed_update_fast_poll(void);
bool binit_ed_input_waiting(void);
void binit_ed_refresh_prompt(void);
bool binit_ed_prompt_poll(void);
rl_voidfunc_t **binit_ed_editor_display_slot(void);
void binit_ed_install_editor_display(void);
void binit_ed_remove_editor_display(void);
rl_voidfunc_t *binit_ed_previous_redisplay(void);

void binit_ed_deprep_install(void);
void binit_ed_deprep_release(void);
bool binit_ed_deprep_active(void);

void binit_ed_install_pre_input_hook(void);
void binit_ed_remove_unused_pre_input_hook(void);
int binit_ed_enable_wait(void);
void binit_ed_remove_wait_hook(void);
bool binit_ed_wait_edit_armed(void);
void binit_ed_wait_edit_display(void);
void binit_ed_finish_wait_edit(void);
void binit_ed_run_wait_dispatch(const char *command, enum binit_wait_redraw redraw, bool preserve_line);

void binit_ed_install_poll_hook(void);
int binit_ed_enable_poll(void);
void binit_ed_detach_poll_hook(void);
void binit_ed_remove_poll_hook(void);
void binit_ed_poll_off(void);
void binit_ed_maybe_remove_poll_hook(void);
bool binit_ed_poll_removal_deferred(void);
bool binit_ed_poll_running(void);
void binit_ed_set_poll_running(bool running);
void binit_ed_set_poll_explicit(bool on);

int binit_ed_enable_keys(void);
void binit_ed_disable_keys(void);
bool binit_ed_owns_word_key(Keymap map);
bool binit_ed_owns_clear_key(Keymap map);

/* display.c */
bool binit_ed_overlay_prompt(void);
void binit_ed_record_entered_line(void);
bool binit_ed_current_layout(struct binit_layout *layout, int *rows, int *columns);
const char *binit_ed_layout_problem(void);
void binit_ed_move_to(int *row, int to_row, int to_column);
void binit_ed_show_job_notices(void);
void binit_ed_hold_job_notices(void);
void binit_ed_release_job_notices(void);
bool binit_ed_notice_poll(void);
void binit_ed_redisplay(void);
void binit_ed_take_line_snapshot(bool interrupted);
void binit_ed_deprep_clear_overlays(bool interrupted, bool done);
void binit_ed_print_report(void);

bool binit_ed_suggestion_visible(void);
void binit_ed_set_suggestion_visible(bool visible);
bool binit_ed_history_painted(void);
void binit_ed_set_history_painted(bool painted);

bool binit_ed_highlighting_enabled(void);
bool binit_ed_highlighting_poll(void);
int binit_ed_enable_highlighting(void);
void binit_ed_disable_highlighting(void);
void binit_ed_refresh_highlighting(void);
void binit_ed_highlight_line_end(void);
void binit_ed_highlight_unload(void);

/* picker.c */
bool binit_ed_path_like(const struct binit_context *ctx, const char *value);
const char *binit_ed_label(const struct binit_context *ctx, const char *value);
void binit_ed_restore_typed_line(struct binit_context *ctx);
void binit_ed_clear_panel(struct binit_context *ctx);
void binit_ed_write_highlighted(const char *text, const char *query, enum binit_match match,
                                const char *base_sgr, bool color);
void binit_ed_replay_input(struct binit_context *ctx, const char *prefix, size_t length);
int binit_ed_picker(struct binit_context *ctx);

/* complete.c */
int binit_ed_native_complete(int count, int key);
void binit_ed_completion_cleanup(void *data);
bool binit_ed_describe_poll(struct binit_context *ctx);
int binit_ed_enable_menu(void);
void binit_ed_disable_menu(void);
bool binit_ed_menu_enabled(void);
int binit_ed_terminal_support(void);
void binit_ed_set_terminal_support(int support);

/* suggest.c */
bool binit_ed_line_measurable(const char *text, size_t size);
bool binit_ed_suggestion_eligible(void);
void binit_ed_history_scan_forget(void);
void binit_ed_shared_history_mark_due(void);
size_t binit_ed_shared_history_lines(const char *const **lines);
const char *binit_ed_history_suggestion(void);
const char *binit_ed_suggestion_problem(void);
const char *binit_ed_suggestion_style(void);
bool binit_ed_suggestions_enabled(void);
bool binit_ed_suggestion_poll(void);
void binit_ed_suggestion_update_poll(void);
int binit_ed_enable_suggestions(void);
void binit_ed_disable_suggestions(void);
void binit_ed_path_suggestion_reset(void);
void binit_ed_refresh_completion_suggestion(void);
void binit_ed_refresh_path_suggestion(void);
void binit_ed_dispatch_path_suggestion(void);
void binit_ed_suggestion_line_end(void);
int binit_ed_accept_word_or_forward_word(int count, int key);
int binit_ed_accept_or_forward_char(int count, int key);
int binit_ed_accept_or_end_of_line(int count, int key);
int binit_ed_accept_or_self_insert(int count, int key);

/* history.c */
bool binit_ed_history_enabled(void);
bool binit_ed_history_live(void);
bool binit_ed_history_context_enabled(void);
bool binit_ed_history_delete_enabled(void);
bool binit_ed_history_input_enabled(void);
void binit_ed_set_history_owns_suggestions(bool owns);
const struct binit_history_context_entry *binit_ed_history_context_at(HIST_ENTRY *current, int offset);
const struct binit_history_context_entry *binit_ed_history_context_for(const char *line);
time_t binit_ed_history_time_for(const char *line);
void binit_ed_select_history_delete(struct binit_context *ctx);
void binit_ed_delete_history_line(const struct binit_context *ctx);
void binit_ed_clear_history_context(void);
void binit_ed_record_prompt_history(void);
void binit_ed_history_mark_command_started(void);
void binit_ed_history_input_hook_update(bool enable);
bool binit_ed_history_options(void);
void binit_ed_refresh_history_results(struct binit_context *ctx, bool scope_changed);
int binit_ed_history_action(WORD_LIST *args);
void binit_ed_history_clear(void);
size_t binit_ed_history_panel(const char **items, const struct binit_layout *layout,
                              int rows, int columns, bool searching);
void binit_ed_history_draw(const char **items, size_t count, int columns, int *row);
int binit_ed_history_tab(int n, int key);
int binit_ed_history_search(int n, int key);
int binit_ed_enable_history(bool live);
void binit_ed_disable_history(void);
void binit_ed_history_line_end(void);
void binit_ed_history_reset_matches(void);
struct binit_binding *binit_ed_history_tab_binding(size_t index);

/* abbr.c */
bool binit_ed_abbreviations_enabled(void);
const char *binit_ed_abbreviation_value(const char *name);
int binit_ed_enable_abbreviations(void);
void binit_ed_disable_abbreviations(void);

#endif

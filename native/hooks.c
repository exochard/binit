#include "editor_internal.h"

struct binit_context *binit_ed_active;

static rl_hook_func_t *previous_pre_input;
static bool pre_input_installed;
static bool wait_enabled;
static bool wait_edit_armed;
static rl_voidfunc_t *wait_previous_display;

static bool history_deprep_active, history_deprep_running, history_deprep_detached;
static rl_voidfunc_t *history_previous_deprep, *history_base_deprep;

static bool poll_installed;
static bool poll_running;
static bool poll_removal_deferred;
static bool poll_explicit;
static long last_poll;
static rl_hook_func_t *previous_event_hook;

static rl_voidfunc_t *previous_redisplay;

static int saved_keyboard_timeout = -1;
static bool fast_poll_highlight, fast_poll_suggestion;

static struct binit_binding word_keys[2], clear_key;
static bool keys_enabled;

const char *binit_ed_alias_lookup(const char *word, size_t length)
{
    char name[257];
    if (!expand_aliases || !length || length >= sizeof name) return NULL;
    memcpy(name, word, length);
    name[length] = '\0';
    const alias_t *alias = find_alias(name);
    return alias ? alias->value : binit_ed_abbreviation_value(name);
}

const char *binit_ed_extra_precommands(void)
{
    const char *extra = get_string_value("BINIT_PRECOMMANDS");
    return extra && *extra ? extra : NULL;
}

int binit_ed_rl_option(const char *name)
{
    const char *value = rl_variable_value(name);
    return value && strcmp(value, "on") == 0;
}

long binit_ed_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int binit_ed_timeline_clock(void)
{
    struct timespec now;
    char value[32];
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return EXECUTION_FAILURE;
    snprintf(value, sizeof value, "%jd", (intmax_t)now.tv_sec * 1000000 + now.tv_nsec / 1000);
    return bind_variable("__binit_log_time", value, 0) ? EXECUTION_SUCCESS : EXECUTION_FAILURE;
}

void binit_ed_terminal_size(int *rows, int *columns)
{
    struct winsize size;
    rl_get_screen_size(rows, columns);
    if (ioctl(fileno(rl_instream), TIOCGWINSZ, &size) == 0 && size.ws_row && size.ws_col) {
        *rows = size.ws_row;
        *columns = size.ws_col;
    }
}

bool binit_ed_panel_color(void)
{
    const char *no_color = get_string_value("NO_COLOR");
    const char *term = get_string_value("TERM");
    return !(no_color && *no_color) && !(term && strcmp(term, "dumb") == 0);
}

rl_command_func_t *binit_ed_bound_function(Keymap map, const char *sequence)
{
    int type;
    rl_command_func_t *function = rl_function_of_keyseq_len(sequence, strlen(sequence), map, &type);
    return type == ISFUNC ? function : NULL;
}

void binit_ed_bind_key(struct binit_binding *binding, Keymap map, int key,
                       rl_command_func_t *current, rl_command_func_t *replacement)
{
    *binding = (struct binit_binding){map, current, true};
    rl_bind_key_in_map(key, replacement, map);
}

void binit_ed_unbind_key(struct binit_binding *binding, int key, rl_command_func_t *replacement)
{
    if (binding->owned && binding->map[key].type == ISFUNC && binding->map[key].function == replacement)
        rl_bind_key_in_map(key, binding->previous, binding->map);
    binding->owned = false;
}

int binit_ed_delegate_binding(struct binit_binding *owned, size_t count, int n, int key,
                              rl_command_func_t *fallback)
{
    for (size_t i = 0; i < count; ++i)
        if (owned[i].owned && owned[i].map == rl_get_keymap() && owned[i].previous)
            return owned[i].previous(n, key);
    return fallback(n, key);
}

static bool reply_in_flight(void)
{
    return binit_path_worker_in_flight(BINIT_PATH_HIGHLIGHT) || binit_path_worker_in_flight(BINIT_PATH_SUGGESTION) ||
           binit_prompt_worker_notify_pending();
}

/* While a reply is in flight Readline's select gets a zero timeout, so the poll
   hook runs at once and waits on the terminal, the daemon and notified workers together. */
static void update_fast_poll(void)
{
    bool on = fast_poll_highlight || fast_poll_suggestion || binit_prompt_worker_notify_pending();
    if (on) {
        int previous = rl_set_keyboard_input_timeout(reply_in_flight() ? 0 : BINIT_FAST_POLL_US);
        if (saved_keyboard_timeout < 0) saved_keyboard_timeout = previous;
    } else if (saved_keyboard_timeout >= 0) {
        rl_set_keyboard_input_timeout(saved_keyboard_timeout);
        saved_keyboard_timeout = -1;
    }
}

void binit_ed_update_fast_poll(void)
{
    update_fast_poll();
}

/* The longest the idle hook waits for a reply: the fast-poll interval while the line
   waits for a lookup, Readline's own timeout while only a prompt worker runs. */
static int reply_wait_ms(void)
{
    if (fast_poll_highlight || fast_poll_suggestion) return BINIT_FAST_POLL_US / 1000;
    int timeout = saved_keyboard_timeout > 0 ? saved_keyboard_timeout : 100000;
    return timeout / 1000 > 0 ? timeout / 1000 : 1;
}

/* True when a key is already waiting, so work for the current line would be stale at once. */
bool binit_ed_input_waiting(void)
{
    if (rl_pending_input || RL_ISSTATE(RL_STATE_MACROINPUT) || !rl_instream) return true;
    int saved_errno = errno;
    struct pollfd input = {.fd = fileno(rl_instream), .events = POLLIN};
    bool ready = poll(&input, 1, 0) > 0;
    errno = saved_errno;
    return ready;
}

void binit_ed_set_fast_poll_highlight(bool on)
{
    fast_poll_highlight = on;
    update_fast_poll();
}

void binit_ed_set_fast_poll_suggestion(bool on)
{
    fast_poll_suggestion = on;
    update_fast_poll();
}

rl_voidfunc_t **binit_ed_editor_display_slot(void)
{
    return rl_redisplay_function == binit_ed_wait_edit_display ? &wait_previous_display : &rl_redisplay_function;
}

void binit_ed_install_editor_display(void)
{
    rl_voidfunc_t **display = binit_ed_editor_display_slot();
    previous_redisplay = *display;
    *display = binit_ed_redisplay;
}

void binit_ed_remove_editor_display(void)
{
    binit_ed_release_job_notices();
    rl_voidfunc_t **display = binit_ed_editor_display_slot();
    if (*display == binit_ed_redisplay) *display = previous_redisplay;
    previous_redisplay = NULL;
}

rl_voidfunc_t *binit_ed_previous_redisplay(void)
{
    return previous_redisplay;
}

static void history_deprep(void)
{
    if (history_deprep_running) {
        if (history_base_deprep && history_base_deprep != history_deprep) history_base_deprep();
        return;
    }
    history_deprep_running = true;
    binit_prompt_worker_line_end();
    binit_ed_release_job_notices();
    binit_ed_highlight_line_end();
    binit_ed_shared_history_mark_due();
    if (rl_outstream) {
        bool interrupted = RL_ISSTATE(RL_STATE_SIGHANDLER) != 0;
        bool done = !interrupted && RL_ISSTATE(RL_STATE_DONE) != 0;
        binit_ed_take_line_snapshot(interrupted);
        if (done) {
            binit_ed_record_entered_line();
            binit_ed_history_mark_command_started();
        }
        binit_ed_deprep_clear_overlays(interrupted, done);
        fflush(rl_outstream);
    }
    binit_ed_history_line_end();
    binit_ed_suggestion_line_end();
    poll_running = false;
    if (history_previous_deprep && history_previous_deprep != history_deprep) history_previous_deprep();
    history_deprep_running = false;
    if (wait_edit_armed) binit_ed_finish_wait_edit();
}

void binit_ed_deprep_install(void)
{
    if (history_deprep_active) return;
    if (!history_deprep_detached) history_base_deprep = rl_deprep_term_function;
    history_previous_deprep = rl_deprep_term_function == history_deprep ? history_base_deprep : rl_deprep_term_function;
    rl_deprep_term_function = history_deprep;
    history_deprep_detached = false;
    history_deprep_active = true;
}

void binit_ed_deprep_release(void)
{
    if (!history_deprep_active || binit_ed_suggestions_enabled() || binit_ed_history_enabled() ||
        binit_ed_highlighting_enabled() || wait_edit_armed || binit_ed_prompt_poll()) return;
    if (rl_deprep_term_function == history_deprep) {
        rl_deprep_term_function = history_previous_deprep;
        history_previous_deprep = NULL;
        history_deprep_detached = false;
    } else {
        history_deprep_detached = true;
    }
    history_deprep_active = false;
}

bool binit_ed_deprep_active(void)
{
    return history_deprep_active;
}

static void restore_readline_signals(void *ignored)
{
    (void)ignored;
    rl_set_signals();
}

static void restore_wait_parser(void *state)
{
    restore_parser_state(state);
}

static void restore_wait_line(void *state)
{
    restore_input_line_state(state);
}

/* Commands Binit runs between keys are not commands the user ran, so the DEBUG trap (the
   preexec hook of shell integrations and history tools) must not see them. The trap is
   ignored through Bash's own trap functions, as `trap '' DEBUG` would, and set again
   afterwards unless the dispatched code installed or removed a DEBUG trap of its own. A
   `trap '' DEBUG` from the dispatched code looks the same as the hold and is not kept. */
extern int signal_is_trapped(int);
extern int signal_is_ignored(int);
extern void ignore_signal(int);
extern void set_signal(int, char *);

static void hold_debug_trap(char **held)
{
    const char *command = trap_list[NSIG];
    *held = NULL;
    if ((uintptr_t)command <= 1u || !signal_is_trapped(NSIG) || signal_is_ignored(NSIG)) return;
    *held = strdup(command);
    if (*held) ignore_signal(NSIG);
}

static void release_debug_trap(void *data)
{
    char **held = data, *command = *held;
    *held = NULL;
    if (!command) return;
    if ((uintptr_t)trap_list[NSIG] == 1u && signal_is_ignored(NSIG)) set_signal(NSIG, command);
    free(command);
}

void binit_ed_run_wait_dispatch(const char *command, enum binit_wait_redraw redraw, bool preserve_line)
{
    sh_parser_state_t state;
    sh_input_line_state_t line;
    char *debug_trap = NULL;
    int status = last_command_exit_value;
    pid_t background = last_asynchronous_pid;
    char *last = get_string_value("_");
    char *saved = last ? strdup(last) : NULL;
    begin_unwind_frame("binit-wait");
    save_parser_state(&state);
    rl_clear_signals();
    add_unwind_protect(free, saved);
    add_unwind_protect(restore_wait_parser, &state);
    if (preserve_line) {
        save_input_line_state(&line);
        add_unwind_protect(restore_wait_line, &line);
    }
    add_unwind_protect(restore_readline_signals, NULL);
    hold_debug_trap(&debug_trap);
    add_unwind_protect(release_debug_trap, &debug_trap);
#ifdef SEVAL_NOTIFY
    int flags = SEVAL_NOTIFY | SEVAL_NOHIST;
#elif defined SEVAL_NOOPTIMIZE
    int flags = SEVAL_NONINT | SEVAL_NOHIST | SEVAL_NOOPTIMIZE;
#else
    int flags = SEVAL_NONINT | SEVAL_NOHIST;
#endif
    parse_and_execute(savestring(command), "binit_wait", flags);
    release_debug_trap(&debug_trap);
    rl_set_signals();
    if (preserve_line) restore_input_line_state(&line);
    restore_parser_state(&state);
    discard_unwind_frame("binit-wait");
    if (saved) {
        SHELL_VAR *lastarg = bind_variable("_", saved, 0);
        if (lastarg) VUNSETATTR(lastarg, att_exported);
    }
    free(saved);
    last_command_exit_value = status;
    last_asynchronous_pid = background;
    const char *changed = redraw == WAIT_REDRAW_EVENT ? get_string_value("__binit_event_changed") : NULL;
    if (redraw == WAIT_REDRAW_ALWAYS || (changed && strcmp(changed, "1") == 0)) {
        rl_clear_visible_line();
        rl_forced_update_display();
    }
}

static bool wait_at_prompt(void)
{
    return interactive_shell && !executing_builtin && !running_trap &&
           !parse_and_execute_level && get_current_prompt_level() == 1;
}

static void stop_wait_edit(void)
{
    wait_edit_armed = false;
    if (rl_redisplay_function == binit_ed_wait_edit_display) {
        rl_redisplay_function = wait_previous_display;
        wait_previous_display = NULL;
    }
    binit_ed_deprep_release();
    binit_ed_remove_unused_pre_input_hook();
}

static bool can_edit_during_wait(void)
{
    return !wait_previous_display && rl_redisplay_function && rl_deprep_term_function &&
           (!history_deprep_active || rl_deprep_term_function == history_deprep);
}

bool binit_ed_wait_edit_armed(void)
{
    return wait_edit_armed;
}

void binit_ed_wait_edit_display(void)
{
    if (wait_previous_display) wait_previous_display();
    if (!wait_edit_armed || !wait_at_prompt() ||
        RL_ISSTATE(RL_STATE_SIGHANDLER | RL_STATE_CALLBACK | RL_STATE_DONE |
                   RL_STATE_DISPATCHING | RL_STATE_COMPLETING)) return;
    stop_wait_edit();
    binit_ed_run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_ALWAYS, true);
}

void binit_ed_finish_wait_edit(void)
{
    if (!wait_at_prompt()) return;
    bool accepted = rl_done && RL_ISSTATE(RL_STATE_DONE) &&
                    !RL_ISSTATE(RL_STATE_EOF | RL_STATE_SIGHANDLER | RL_STATE_CALLBACK);
    stop_wait_edit();
    if (accepted) binit_ed_run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_NONE, true);
}

static int pre_input_hook(void)
{
    if (previous_pre_input && previous_pre_input != pre_input_hook) previous_pre_input();
    if (!wait_at_prompt()) return 0;
    if (wait_edit_armed) stop_wait_edit();
    if (poll_removal_deferred && !poll_running) binit_ed_detach_poll_hook();
    else binit_ed_remove_unused_pre_input_hook();
    binit_ed_record_prompt_history();
    if (!wait_enabled) return 0;
    SHELL_VAR *pending = find_variable("__binit_wait_pending");
    if (!pending || !value_cell(pending) || strcmp(value_cell(pending), "1") != 0) return 0;
    const char *edit = get_string_value("BINIT_WAIT_EDIT");
    bool allow_edit = edit && strcmp(edit, "1") == 0 && can_edit_during_wait();
    binit_ed_run_wait_dispatch(allow_edit ? "__binit_wait_dispatch edit" : "__binit_wait_dispatch",
                               WAIT_REDRAW_ALWAYS, false);
    const char *yielded = allow_edit ? get_string_value("__binit_wait_yielded") : NULL;
    if (!yielded || strcmp(yielded, "1") != 0) return 0;
    if (!can_edit_during_wait()) {
        binit_ed_run_wait_dispatch("__binit_wait_dispatch resume", WAIT_REDRAW_ALWAYS, false);
        return 0;
    }
    wait_edit_armed = true;
    wait_previous_display = rl_redisplay_function;
    rl_redisplay_function = binit_ed_wait_edit_display;
    binit_ed_deprep_install();
    return 0;
}

void binit_ed_install_pre_input_hook(void)
{
    if (!pre_input_installed) {
        previous_pre_input = rl_pre_input_hook;
        rl_pre_input_hook = pre_input_hook;
        pre_input_installed = true;
    }
}

void binit_ed_remove_unused_pre_input_hook(void)
{
    if (wait_enabled || wait_edit_armed || binit_ed_history_input_enabled() || poll_removal_deferred ||
        rl_pre_input_hook != pre_input_hook) return;
    rl_pre_input_hook = previous_pre_input;
    pre_input_installed = false;
    previous_pre_input = NULL;
}

int binit_ed_enable_wait(void)
{
    wait_enabled = true;
    binit_ed_install_pre_input_hook();
    return EXECUTION_SUCCESS;
}

void binit_ed_remove_wait_hook(void)
{
    wait_enabled = false;
    binit_ed_remove_unused_pre_input_hook();
}

static bool pump_ready_input(void)
{
    if (rl_readline_version != 0x0803 || !rl_instream) return false;
    int saved_errno = errno;
    bool transferred = false;
    struct pollfd fd = {.fd = fileno(rl_instream), .events = POLLIN};
    unsigned char byte;
    if (poll(&fd, 1, 0) > 0) {
        ssize_t count = read(fd.fd, &byte, 1);
        if (count == 1) {
            binit_prompt_worker_input();
            rl_stuff_char(byte);
            transferred = true;
        }
        else if (count == 0) rl_stuff_char(EOF);
    }
    errno = saved_errno;
    return transferred;
}

static int poll_hook(void)
{
    if ((interrupt_state || terminating_signal) && rl_signal_event_hook) {
        binit_prompt_worker_input();
        poll_running = false;
        (*rl_signal_event_hook)();
    }
    binit_ed_show_job_notices();
    bool input = pump_ready_input();
    if (poll_running || poll_removal_deferred) return 0;
    poll_running = true;
    if (previous_event_hook && previous_event_hook != poll_hook) previous_event_hook();
    if (!input) {
        if (!binit_ed_active && !(interrupt_state || terminating_signal) && !RL_ISSTATE(RL_STATE_MACROINPUT))
            binit_path_worker_wait_reply(reply_wait_ms());
        binit_ed_refresh_highlighting();
        binit_ed_refresh_completion_suggestion();
        if (binit_ed_suggestions_enabled()) binit_ed_refresh_path_suggestion();
    }
    poll_running = false;
    /* The prompt callback is shell code, and Ctrl-C can leave it by a jump to the top level;
       like the event dispatch below, it runs after the running mark is cleared. */
    if (!input) binit_ed_refresh_prompt();
    update_fast_poll();
    if (!poll_installed || poll_removal_deferred || !interactive_shell || executing_builtin || running_trap ||
        parse_and_execute_level || get_current_prompt_level() != 1 || rl_end != 0) return 0;
    SHELL_VAR *pending = find_variable("__binit_dispatch_pending");
    if (!pending || !value_cell(pending) || strcmp(value_cell(pending), "1") != 0) return 0;
    int saved_errno = errno;
    long now = binit_ed_milliseconds();
    errno = saved_errno;
    if (now <= 0 || (last_poll > 0 && now >= last_poll && now - last_poll < 250)) return 0;
    last_poll = now;
    binit_ed_run_wait_dispatch("__binit_event_dispatch", WAIT_REDRAW_EVENT, false);
    return 0;
}

void binit_ed_install_poll_hook(void)
{
    poll_removal_deferred = false;
    binit_ed_remove_unused_pre_input_hook();
    if (!poll_installed) {
        previous_event_hook = rl_event_hook;
        rl_event_hook = poll_hook;
        last_poll = 0;
        poll_installed = true;
    }
}

int binit_ed_enable_poll(void)
{
    poll_explicit = true;
    binit_ed_install_poll_hook();
    return EXECUTION_SUCCESS;
}

void binit_ed_detach_poll_hook(void)
{
    poll_removal_deferred = false;
    binit_ed_remove_unused_pre_input_hook();
    if (poll_installed && rl_event_hook == poll_hook) rl_event_hook = previous_event_hook;
    poll_installed = false;
    last_poll = 0;
    previous_event_hook = NULL;
}

void binit_ed_remove_poll_hook(void)
{
    bool in_key_loop = poll_running ||
        RL_ISSTATE(RL_STATE_READCMD | RL_STATE_MOREINPUT | RL_STATE_DISPATCHING | RL_STATE_SIGHANDLER) ||
        rl_pending_signal() || (&_rl_handling_signal && _rl_handling_signal);
    if (in_key_loop && rl_event_hook == poll_hook && !previous_event_hook) {
        poll_removal_deferred = true;
        binit_ed_install_pre_input_hook();
        return;
    }
    binit_ed_detach_poll_hook();
}

void binit_ed_maybe_remove_poll_hook(void)
{
    if (!binit_ed_suggestion_poll() && !binit_ed_highlighting_poll() && !poll_explicit && !binit_ed_notice_poll() &&
        !binit_ed_prompt_poll())
        binit_ed_remove_poll_hook();
}

void binit_ed_poll_off(void)
{
    poll_explicit = false;
    binit_ed_maybe_remove_poll_hook();
}

bool binit_ed_poll_removal_deferred(void) { return poll_removal_deferred; }
bool binit_ed_poll_running(void) { return poll_running; }
void binit_ed_set_poll_running(bool running) { poll_running = running; }
void binit_ed_set_poll_explicit(bool on) { poll_explicit = on; }

int binit_ed_enable_keys(void)
{
    if (keys_enabled) return EXECUTION_SUCCESS;
    const char *term = get_string_value("TERM");
    if ((rl_readline_state & RL_STATE_INITIALIZED) == 0 || !term || strcmp(term, "dumb") == 0) return EXECUTION_FAILURE;
    struct termios settings;
    bool erase_known_other = rl_instream && tcgetattr(fileno(rl_instream), &settings) == 0 && settings.c_cc[VERASE] != '\b';
    const char *names[] = {"emacs-standard", "vi-insert"};
    for (size_t i = 0; i < 2 && erase_known_other; ++i) {
        Keymap map = rl_get_keymap_by_name(names[i]);
        if (map && map['\b'].type == ISFUNC && map['\b'].function == rl_rubout)
            binit_ed_bind_key(&word_keys[i], map, '\b', rl_rubout, rl_backward_kill_word);
    }
    Keymap insert = rl_get_keymap_by_name("vi-insert");
    if (insert && insert[CTRL('L')].type == ISFUNC && insert[CTRL('L')].function == rl_insert)
        binit_ed_bind_key(&clear_key, insert, CTRL('L'), rl_insert, rl_clear_screen);
    keys_enabled = true;
    return EXECUTION_SUCCESS;
}

void binit_ed_disable_keys(void)
{
    for (size_t i = 0; i < 2; ++i) binit_ed_unbind_key(&word_keys[i], '\b', rl_backward_kill_word);
    binit_ed_unbind_key(&clear_key, CTRL('L'), rl_clear_screen);
    keys_enabled = false;
}

bool binit_ed_owns_word_key(Keymap map)
{
    for (size_t i = 0; i < 2; ++i)
        if (word_keys[i].owned && word_keys[i].map == map && binit_ed_bound_function(map, "\b") == rl_backward_kill_word)
            return true;
    return false;
}

bool binit_ed_owns_clear_key(Keymap map)
{
    return clear_key.owned && clear_key.map == map && binit_ed_bound_function(map, "\014") == rl_clear_screen;
}

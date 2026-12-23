#include "editor_internal.h"

#ifdef BINIT_EXPECTED_BASH
#if DEFAULT_COMPAT_LEVEL != BINIT_EXPECTED_BASH || \
    RL_READLINE_VERSION != (0x0800 + BINIT_EXPECTED_BASH % 10)
#error "release module requires matching Bash and Readline headers"
#endif
#endif

extern struct builtin binit_complete_struct;

/* A plugin hook that starts a process, even as <(...), replaces $!, which belongs to the user's
   last background command. The dispatcher holds the value while hooks run. */
static int background_pid(WORD_LIST *args)
{
    static pid_t held;
    static bool holding;
    if (!args || args->next) return EX_USAGE;
    if (strcmp(args->word->word, "hold") == 0) {
        held = last_asynchronous_pid;
        holding = true;
    } else if (strcmp(args->word->word, "release") == 0) {
        /* The module can load between the two calls, with nothing held yet. */
        if (holding) last_asynchronous_pid = held;
        holding = false;
    } else {
        return EX_USAGE;
    }
    return EXECUTION_SUCCESS;
}

static int print_capabilities(WORD_LIST *args)
{
    static const char *const list[] = {
        "menu", "suggestions", "suggestion-options", "history", "history-context",
        "abbreviations", "keys", "wait", "poll", "effects", "prompt-worker", "prompt-notify",
        "prompt-git-status", "report",
#ifdef BINIT_HIGHLIGHT
        "highlighting", "highlight-options",
#endif
    };
    if (args) {
        if (args->next) return EX_USAGE;
        const char *wanted = args->word->word;
        for (size_t i = 0; i < sizeof list / sizeof *list; ++i)
            if (strcmp(list[i], wanted) == 0) return EXECUTION_SUCCESS;
        return EXECUTION_FAILURE;
    }
    for (size_t i = 0; i < sizeof list / sizeof *list; ++i) puts(list[i]);
    return EXECUTION_SUCCESS;
}

static void print_editor_status(void)
{
    const char *menu = binit_ed_menu_enabled() ? binit_ed_terminal_support() < 0 ? "unavailable" : "on" : "off";
    printf("%-14s%s\n%-14s%s\n%-14s%s\n", "menu", menu,
           "suggestions", binit_ed_suggestions_enabled() ? "on" : "off",
           "history", binit_ed_history_enabled() ? binit_ed_history_live() ? "live" : "search" : "off");
#ifdef BINIT_HIGHLIGHT
    printf("%-14s%s\n", "highlighting", binit_ed_highlighting_enabled() ? "on" : "off");
#else
    printf("%-14s%s\n", "highlighting", "not built");
#endif
    if (binit_ed_abbreviations_enabled()) printf("%-14s%s\n", "abbreviations", "on");
    Keymap map = rl_get_keymap_by_name(rl_editing_mode == 1 ? "emacs-standard" : "vi-insert");
    if (map) {
#define KEY_ROW "\n              "
        char keys[256] = "";
        rl_command_func_t *tab = binit_ed_bound_function(map, "\t");
        strcat(keys, tab == binit_ed_native_complete || tab == rl_complete || tab == rl_menu_complete ||
               tab == rl_backward_menu_complete ? "tab complete" :
               tab == binit_ed_history_tab ? "tab history or complete" : "tab custom");
        if (binit_ed_suggestions_enabled() && binit_ed_bound_function(map, "\033[C") == binit_ed_accept_or_forward_char)
            strcat(keys, KEY_ROW "right accept");
        rl_command_func_t *forward = binit_ed_bound_function(map, "\006");
        if (binit_ed_suggestions_enabled() &&
            (forward == binit_ed_accept_or_forward_char || forward == binit_ed_accept_or_self_insert))
            strcat(keys, KEY_ROW "ctrl-f accept");
        if (binit_ed_history_enabled() && binit_ed_bound_function(map, "\022") == binit_ed_history_search)
            strcat(keys, KEY_ROW "ctrl-r history");
        if (binit_ed_owns_word_key(map)) strcat(keys, KEY_ROW "ctrl-backspace word");
        if (binit_ed_owns_clear_key(map)) strcat(keys, KEY_ROW "ctrl-l clear");
        printf("%-14s%s\n", "keys", keys);
#undef KEY_ROW
    }
}

BINIT_EXPORT int binit_complete_builtin(WORD_LIST *arguments)
{
    const char *action = arguments ? arguments->word->word : "status";
    if (strcmp(action, "capabilities") == 0) return print_capabilities(arguments->next);
    if (strcmp(action, "background") == 0) return background_pid(arguments->next);
    if (strcmp(action, "request") == 0) return binit_worker_request(arguments->next);
    if (strcmp(action, "history") == 0) return binit_ed_history_action(arguments->next);
    if (strcmp(action, "prompt-worker") == 0) return binit_prompt_worker(arguments->next);
    if (strcmp(action, "effects") == 0) return binit_effects(arguments->next);
    if (strcmp(action, "clock") == 0) return arguments->next ? EX_USAGE : binit_ed_timeline_clock();
    if (strcmp(action, "editor") == 0) {
        WORD_LIST *feature = arguments->next;
        WORD_LIST *setting = feature ? feature->next : NULL;
        if (feature && !setting && strcmp(feature->word->word, "report") == 0) {
            binit_ed_print_report();
            return EXECUTION_SUCCESS;
        }
        if (feature && !setting && strcmp(feature->word->word, "status") == 0) {
            print_editor_status();
            return EXECUTION_SUCCESS;
        }
        if (!feature || !setting || setting->next) return EX_USAGE;
        if (strcmp(feature->word->word, "history") == 0) {
            if (strcmp(setting->word->word, "on") == 0) {
                const char *mode = get_string_value("BINIT_HISTORY_MODE");
                if (mode && strcmp(mode, "search") != 0 && strcmp(mode, "live") != 0) {
                    builtin_error("BINIT_HISTORY_MODE must be search or live");
                    return EXECUTION_FAILURE;
                }
                if (!binit_ed_history_options()) return EXECUTION_FAILURE;
                int result = binit_ed_enable_history(mode && strcmp(mode, "live") == 0);
                if (result == EXECUTION_SUCCESS) binit_ed_history_input_hook_update(binit_ed_history_context_enabled());
                return result;
            }
            if (strcmp(setting->word->word, "live") == 0) {
                if (!binit_ed_history_options()) return EXECUTION_FAILURE;
                int result = binit_ed_enable_history(true);
                if (result == EXECUTION_SUCCESS) binit_ed_history_input_hook_update(binit_ed_history_context_enabled());
                return result;
            }
            if (strcmp(setting->word->word, "off") == 0) {binit_ed_disable_history(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "abbreviations") == 0) {
            if (strcmp(setting->word->word, "on") == 0) return binit_ed_enable_abbreviations();
            if (strcmp(setting->word->word, "auto") == 0) {
                SHELL_VAR *table = find_variable("BINIT_ABBREVIATIONS");
                return table && assoc_p(table) ? binit_ed_enable_abbreviations() : EXECUTION_SUCCESS;
            }
            if (strcmp(setting->word->word, "off") == 0) {binit_ed_disable_abbreviations(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "keys") == 0) {
            if (strcmp(setting->word->word, "on") == 0) return binit_ed_enable_keys();
            if (strcmp(setting->word->word, "off") == 0) {binit_ed_disable_keys(); return EXECUTION_SUCCESS;}
            return EX_USAGE;
        }
        if (strcmp(feature->word->word, "suggestions") == 0) {
            if (strcmp(setting->word->word, "providers") == 0) {binit_ed_suggestion_update_poll(); return EXECUTION_SUCCESS;}
            if (strcmp(setting->word->word, "on") == 0) {
                binit_ed_set_history_owns_suggestions(false);
                return binit_ed_enable_suggestions();
            }
            if (strcmp(setting->word->word, "off") == 0) {
                binit_ed_set_history_owns_suggestions(false);
                binit_ed_disable_suggestions();
                return EXECUTION_SUCCESS;
            }
        }
        if (strcmp(feature->word->word, "highlighting") == 0) {
            if (strcmp(setting->word->word, "on") == 0) return binit_ed_enable_highlighting();
            if (strcmp(setting->word->word, "off") == 0) {binit_ed_disable_highlighting(); return EXECUTION_SUCCESS;}
        }
        return EX_USAGE;
    }
    if (arguments && arguments->next) return EX_USAGE;
    if (strcmp(action, "on") == 0) return binit_ed_enable_menu();
    if (strcmp(action, "wait") == 0) return binit_ed_enable_wait();
    if (strcmp(action, "poll") == 0) return binit_ed_enable_poll();
    if (strcmp(action, "poll-off") == 0) {binit_ed_poll_off(); return EXECUTION_SUCCESS;}
    if (strcmp(action, "off") == 0) {binit_ed_disable_menu(); return EXECUTION_SUCCESS;}
    if (strcmp(action, "status") != 0) return EX_USAGE;
    printf("%-14s%s\n", "menu", binit_ed_menu_enabled() ? binit_ed_terminal_support() < 0 ? "unavailable" : "on" : "off");
    return EXECUTION_SUCCESS;
}

BINIT_EXPORT int binit_complete_builtin_load(char *name)
{
    (void)name;
    if (strcmp(dist_version, DISTVERSION) != 0 || rl_readline_version != RL_READLINE_VERSION) {
        builtin_error("native module requires Bash %s and Readline %d.%d", DISTVERSION, RL_VERSION_MAJOR, RL_VERSION_MINOR);
        return 0;
    }
    Dl_info info;
    if (dladdr(&binit_complete_struct, &info) == 0) return 0;
    void *handle = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
    if (!handle) return 0;
    dlclose(handle);
    return 1;
}

BINIT_EXPORT void binit_complete_builtin_unload(char *name)
{
    (void)name;
    binit_ed_remove_wait_hook();
    binit_ed_disable_keys();
    binit_ed_disable_history();
    binit_ed_clear_history_context();
    binit_ed_disable_suggestions();
    binit_prompt_worker_close();
    binit_ed_remove_poll_hook();
    binit_ed_set_poll_explicit(false);
    binit_ed_highlight_unload();
    binit_ed_disable_menu();
}

static char *documentation[] = {
    "Control Binit's completion menu in the current shell.",
    "Bash completion providers supply candidates; enter inserts, esc closes.", NULL
};
BINIT_EXPORT struct builtin binit_complete_struct = {
    "binit_complete", binit_complete_builtin, BUILTIN_ENABLED,
    documentation, "binit_complete [on|off|wait|status]", NULL
};

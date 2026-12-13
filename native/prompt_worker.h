#ifndef BINIT_PROMPT_WORKER_H
#define BINIT_PROMPT_WORKER_H
#include <stdbool.h>
#include <stddef.h>

int binit_prompt_worker(WORD_LIST *arguments);
void binit_prompt_worker_input(void);
void binit_prompt_worker_close(void);
void binit_prompt_worker_line_end(void);
bool binit_prompt_worker_notify_pending(void);
bool binit_prompt_worker_notice_ready(void);
bool binit_prompt_worker_take_notice(char *command, size_t size);
/* Implemented by the editor: keeps its idle hook running while a notified worker is pending. */
void binit_ed_prompt_notice_armed(void);

enum binit_path_channel {
    BINIT_PATH_HIGHLIGHT = 0,
    BINIT_PATH_SUGGESTION = 1,
    BINIT_PATH_OPTIONS = 2,
    BINIT_PATH_RPC = 3,
    BINIT_PATH_GIT_STATUS = 4
};

int binit_path_worker_start(enum binit_path_channel channel, const char *manager, const char *request, size_t size);
int binit_path_worker_take(enum binit_path_channel channel, char *result, size_t size, size_t *length);
void binit_path_worker_close(enum binit_path_channel channel);
void binit_path_worker_hold(enum binit_path_channel channel, bool held);
void binit_path_worker_cancel(enum binit_path_channel channel);
int binit_path_worker_fd(enum binit_path_channel channel);
bool binit_path_worker_in_flight(enum binit_path_channel channel);
int binit_path_worker_wait_reply(int ms);
int binit_daemon_rpc(const char *manager, const char *payload, size_t payload_size,
                     char *reply, size_t reply_cap, size_t *reply_len, int timeout_ms);

#endif

#ifndef BINIT_PROMPT_WORKER_H
#define BINIT_PROMPT_WORKER_H
#include <stdbool.h>
#include <stddef.h>

int binit_prompt_worker(WORD_LIST *arguments);
void binit_prompt_worker_input(void);
void binit_prompt_worker_close(void);

enum binit_path_channel {
    BINIT_PATH_HIGHLIGHT = 0,
    BINIT_PATH_SUGGESTION = 1,
    BINIT_PATH_OPTIONS = 2,
    BINIT_PATH_RPC = 3
};

int binit_path_worker_start(enum binit_path_channel channel, const char *manager, const char *request, size_t size);
void binit_path_worker_wait_brief(enum binit_path_channel channel, int ms);
int binit_path_worker_take(enum binit_path_channel channel, char *result, size_t size, size_t *length);
void binit_path_worker_close(enum binit_path_channel channel);
int binit_path_worker_fd(enum binit_path_channel channel);
bool binit_path_worker_in_flight(enum binit_path_channel channel);
int binit_path_worker_wait_reply(int ms);
int binit_daemon_rpc(const char *manager, const char *payload, size_t payload_size,
                     char *reply, size_t reply_cap, size_t *reply_len, int timeout_ms);

#endif

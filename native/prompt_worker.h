#ifndef BINIT_PROMPT_WORKER_H
#define BINIT_PROMPT_WORKER_H
#include <stddef.h>

int binit_prompt_worker(WORD_LIST *arguments);
void binit_prompt_worker_input(void);
void binit_prompt_worker_close(void);
enum binit_path_channel { BINIT_PATH_HIGHLIGHT, BINIT_PATH_SUGGESTION, BINIT_PATH_OPTIONS };
int binit_path_worker_start(enum binit_path_channel channel, const char *manager, const char *request, size_t size);
int binit_path_worker_take(enum binit_path_channel channel, char *result, size_t size, size_t *length);
void binit_path_worker_close(enum binit_path_channel channel);
int binit_path_worker_fd(enum binit_path_channel channel);

#endif

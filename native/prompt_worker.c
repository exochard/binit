#define _GNU_SOURCE 1
#include <config.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "builtins.h"
#include "general.h"
#include "shell.h"
#include "variables.h"
#include <readline/readline.h>
#include "prompt_worker.h"
#include "highlight.h"

#define RESULT_LIMIT 512u
#define ARGUMENT_LIMIT 32u
#define CONTEXT_LIMIT 65536u
#define PROMPT_SLOTS 8u
#define DAEMON_MAX_PAYLOAD 65536u
#define DAEMON_HEADER_LEN 10u
#define DAEMON_CHANNEL_CANCEL 0xffu

static void write_le32(unsigned char *p, uint32_t v);
static void daemon_check_fork(void);
static void daemon_drain(void);
static void daemon_send_cancel(uint32_t req_id);

struct prompt_slot {
    char name[32];
    int connection;
    bool cancelled, ready;
    /* A notified slot outlives key presses; its callback runs when the result arrives at the prompt. */
    bool notify;
    int command_number;
    char callback[64], owner[65];
    /* A daemon-backed slot waits for a Git status reply instead of a worker process. */
    bool daemon;
    uint32_t req_id;
    size_t used;
    char data[RESULT_LIMIT + 1u];
    char *directory, *generation;
    struct stat cwd;
};

static struct prompt_slot prompt_slots[PROMPT_SLOTS];
static bool prompt_slots_initialized;
static rl_getc_func_t *previous_getc;
static int prompt_getc(FILE *stream);

/* Persistent per-shell sandboxed Rust helper daemon (`binit __editor-daemon`).
   Channels multiplex highlight, path-suggestion, option/summary, and fast RPC frames
   over one O_CLOEXEC Unix socketpair guarded by owner PID so subshells never interfere. */
static int daemon_fd = -1;
static pid_t daemon_pid = -1;
static pid_t daemon_owner_pid;
static char daemon_manager[4096];
static uint32_t daemon_next_req_id;
static unsigned char daemon_rx[131072];
static size_t daemon_rx_used;

static char highlight_reply[BINIT_HIGHLIGHT_TOKENS + 1u];
static char suggestion_reply[1025];
static char options_reply[65537];
static char rpc_reply[65537];
static char status_reply[RESULT_LIMIT + 1u];

static struct path_channel {
    uint32_t req_id;
    bool pending, ready, cancelled, held;
    unsigned char status;
    size_t used, capacity;
    char *data;
} path_channels[] = {
    [BINIT_PATH_HIGHLIGHT] = {.capacity = sizeof highlight_reply, .data = highlight_reply},
    [BINIT_PATH_SUGGESTION] = {.capacity = sizeof suggestion_reply, .data = suggestion_reply},
    [BINIT_PATH_OPTIONS] = {.capacity = sizeof options_reply, .data = options_reply},
    [BINIT_PATH_RPC] = {.capacity = sizeof rpc_reply, .data = rpc_reply},
    [BINIT_PATH_GIT_STATUS] = {.capacity = sizeof status_reply, .data = status_reply},
};

static void ensure_slots_init(void)
{
    if (prompt_slots_initialized) return;
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        prompt_slots[i].connection = -1;
        prompt_slots[i].command_number = -1;
        prompt_slots[i].name[0] = '\0';
    }
    strcpy(prompt_slots[0].name, "default");
    prompt_slots_initialized = true;
}

static bool valid_slot_name(const char *name)
{
    if (!name || !*name || strlen(name) >= sizeof prompt_slots[0].name) return false;
    for (const char *p = name; *p; ++p) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static struct prompt_slot *find_slot(const char *name, bool create)
{
    ensure_slots_init();
    if (!name || strcmp(name, "default") == 0) return &prompt_slots[0];
    if (!valid_slot_name(name)) return NULL;
    struct prompt_slot *empty = NULL;
    for (size_t i = 1; i < PROMPT_SLOTS; ++i) {
        if (strcmp(prompt_slots[i].name, name) == 0) return &prompt_slots[i];
        if (!empty && !prompt_slots[i].name[0]) empty = &prompt_slots[i];
    }
    if (!create || !empty) return NULL;
    snprintf(empty->name, sizeof empty->name, "%s", name);
    return empty;
}

static const char *value(const char *name)
{
    const char *text = get_string_value(name);
    return text ? text : "";
}

static bool slot_running(const struct prompt_slot *slot)
{
    return slot->connection >= 0 || slot->daemon;
}

/* Only a new request installs the key hook. A cancel or a read can run from inside a picker
   that swapped in its own reader, and installing over that reader would make the two call
   each other forever; those paths only remove the hook. */
static void set_input_hook(bool install)
{
    ensure_slots_init();
    bool waiting = false;
    for (size_t i = 0; i < PROMPT_SLOTS; ++i)
        waiting |= slot_running(&prompt_slots[i]) && !prompt_slots[i].cancelled;
    for (size_t i = 0; i < sizeof path_channels / sizeof *path_channels; ++i)
        waiting |= path_channels[i].pending && !path_channels[i].cancelled;
    if (waiting && rl_getc_function) {
        if (!install) return;
        if (rl_getc_function != prompt_getc) {
            previous_getc = rl_getc_function;
            rl_getc_function = prompt_getc;
        }
    } else if (rl_getc_function == prompt_getc) {
        rl_getc_function = previous_getc;
    }
}

static void update_input_hook(void)
{
    set_input_hook(false);
}

static void close_slot(struct prompt_slot *slot)
{
    if (slot->connection >= 0) close(slot->connection);
    if (slot->daemon && path_channels[BINIT_PATH_GIT_STATUS].req_id == slot->req_id) {
        if (path_channels[BINIT_PATH_GIT_STATUS].pending && !path_channels[BINIT_PATH_GIT_STATUS].ready)
            daemon_send_cancel(slot->req_id);
        binit_path_worker_close(BINIT_PATH_GIT_STATUS);
    }
    slot->daemon = false;
    slot->connection = -1;
    slot->ready = slot->cancelled = slot->notify = false;
    slot->command_number = -1;
    slot->callback[0] = slot->owner[0] = '\0';
    slot->used = 0;
    free(slot->directory);
    free(slot->generation);
    slot->directory = slot->generation = NULL;
    update_input_hook();
}

static void daemon_close_fd(void)
{
    if (daemon_fd >= 0) close(daemon_fd);
    daemon_fd = -1;
    daemon_rx_used = 0;
    if (daemon_pid > 0 && daemon_owner_pid == getpid()) {
        (void)waitpid(daemon_pid, NULL, WNOHANG);
    }
    daemon_pid = -1;
    daemon_owner_pid = 0;
    daemon_manager[0] = '\0';
}

static void daemon_check_fork(void)
{
    if (daemon_fd >= 0 && daemon_owner_pid != getpid()) {
        close(daemon_fd);
        daemon_fd = -1;
        daemon_pid = -1;
        daemon_owner_pid = 0;
        daemon_rx_used = 0;
        daemon_manager[0] = '\0';
        for (size_t i = 0; i < sizeof path_channels / sizeof *path_channels; ++i) {
            path_channels[i].pending = path_channels[i].ready = path_channels[i].cancelled = false;
            path_channels[i].used = 0;
        }
    }
}

void binit_prompt_worker_close(void)
{
    ensure_slots_init();
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) close_slot(&prompt_slots[i]);
    for (size_t i = 0; i < sizeof path_channels / sizeof *path_channels; ++i) {
        path_channels[i].pending = path_channels[i].ready = path_channels[i].cancelled = false;
        path_channels[i].used = 0;
    }
    daemon_close_fd();
    update_input_hook();
}

static void collect_daemon_slot(struct prompt_slot *slot)
{
    struct path_channel *channel = &path_channels[BINIT_PATH_GIT_STATUS];
    daemon_drain();
    if (!channel->pending || channel->req_id != slot->req_id || channel->cancelled ||
        (!channel->ready && daemon_fd < 0)) {
        if (channel->req_id == slot->req_id) binit_path_worker_close(BINIT_PATH_GIT_STATUS);
        slot->daemon = false;
        update_input_hook();
        return;
    }
    if (!channel->ready) return;
    bool valid = channel->status == 0 && channel->used && channel->used <= RESULT_LIMIT &&
                 !memchr(channel->data, '\0', channel->used);
    if (valid) {
        memcpy(slot->data, channel->data, channel->used);
        slot->used = channel->used;
        slot->data[slot->used] = '\0';
    }
    slot->ready = valid && !slot->cancelled;
    slot->daemon = false;
    binit_path_worker_close(BINIT_PATH_GIT_STATUS);
}

static void collect_slot(struct prompt_slot *slot)
{
    if (slot->daemon) {
        collect_daemon_slot(slot);
        return;
    }
    while (slot->connection >= 0) {
        ssize_t count = read(slot->connection, slot->data + slot->used, sizeof(slot->data) - slot->used);
        if (count > 0) {
            slot->used += (size_t)count;
            if (slot->used >= sizeof(slot->data)) close_slot(slot);
        } else if (count == 0) {
            close(slot->connection);
            slot->connection = -1;
            slot->data[slot->used] = '\0';
            slot->ready = !slot->cancelled && slot->used && !memchr(slot->data, '\0', slot->used);
            update_input_hook();
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            break;
        } else {
            close_slot(slot);
        }
    }
}

static void cancel_requests(bool keep_notified)
{
    int saved_errno = errno;
    ensure_slots_init();
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        struct prompt_slot *slot = &prompt_slots[i];
        if (keep_notified && slot->notify) continue;
        if (slot_running(slot) && !slot->cancelled) {
            collect_slot(slot);
            if (slot->connection >= 0) {
                (void)shutdown(slot->connection, SHUT_WR);
                slot->cancelled = true;
            } else if (slot->daemon) {
                close_slot(slot);
            }
        }
    }
    /* Cancel in-flight daemon lookups by notifying the daemon and marking the channel cancelled. */
    daemon_check_fork();
    bool keep_status = false;
    for (size_t i = 0; i < PROMPT_SLOTS; ++i)
        keep_status |= keep_notified && prompt_slots[i].notify && prompt_slots[i].daemon;
    for (size_t i = 0; i < sizeof path_channels / sizeof *path_channels; ++i) {
        if ((keep_status && i == BINIT_PATH_GIT_STATUS) || path_channels[i].held) continue;
        if (path_channels[i].pending && !path_channels[i].cancelled) {
            path_channels[i].cancelled = true;
            daemon_send_cancel(path_channels[i].req_id);
        }
    }
    update_input_hook();
    errno = saved_errno;
}

void binit_prompt_worker_input(void)
{
    cancel_requests(true);
}

/* The accepted or abandoned line ends every request, notified ones included:
   a result computed before the command runs would describe the old state. */
void binit_prompt_worker_line_end(void)
{
    cancel_requests(false);
}

/* True while a notified request still runs. A daemon reply that has already arrived is collected
   first: the event hook waits with a zero timeout while this holds, and nothing would wake it. */
bool binit_prompt_worker_notify_pending(void)
{
    ensure_slots_init();
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        struct prompt_slot *slot = &prompt_slots[i];
        if (slot->notify && slot->daemon && !slot->cancelled) collect_daemon_slot(slot);
        if (slot->notify && slot_running(slot) && !slot->cancelled) return true;
    }
    return false;
}

/* Reads finished notified workers and writes the refresh command for one that is ready, once. */
bool binit_prompt_worker_take_notice(char *command, size_t size)
{
    ensure_slots_init();
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        struct prompt_slot *slot = &prompt_slots[i];
        if (!slot->notify) continue;
        if (slot_running(slot)) collect_slot(slot);
        if (slot_running(slot)) continue;
        slot->notify = false;
        if (!slot->ready || slot->command_number != current_command_number) {
            close_slot(slot);
            continue;
        }
        int written = snprintf(command, size, "__binit_prompt_refresh %s %s", slot->callback, slot->owner);
        if (written > 0 && (size_t)written < size) return true;
    }
    return false;
}

bool binit_prompt_worker_notice_ready(void)
{
    ensure_slots_init();
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        struct prompt_slot *slot = &prompt_slots[i];
        if (slot->notify && slot_running(slot)) collect_slot(slot);
        if (slot->notify && !slot_running(slot)) return true;
    }
    return false;
}

static int prompt_getc(FILE *stream)
{
    int byte = previous_getc(stream);
    binit_prompt_worker_input();
    return byte;
}

static bool append_size(size_t *total, const char *word)
{
    size_t length = strnlen(word, CONTEXT_LIMIT) + 1;
    if (length > CONTEXT_LIMIT - *total) return false;
    *total += length;
    return true;
}

static bool allowed(const char *entry)
{
    return strncmp(entry, "LD_", 3) != 0 && strncmp(entry, "DYLD_", 5) != 0 &&
        strncmp(entry, "GLIBC_TUNABLES=", 15) != 0 && strncmp(entry, "GCONV_PATH=", 11) != 0 &&
        strncmp(entry, "BASH_FUNC_", 10) != 0;
}

static int launch_with_pid(char *const arguments[], char *const environment[], pid_t *out_pid)
{
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0) return -1;
    int parent = sockets[0], child = sockets[1];
    if (parent < 3 || child < 3 || fcntl(parent, F_SETFL, O_NONBLOCK) < 0) goto fail;
    posix_spawn_file_actions_t files;
    if (posix_spawn_file_actions_init(&files) != 0) goto fail;
    int error = posix_spawn_file_actions_adddup2(&files, child, STDIN_FILENO);
    if (!error) error = posix_spawn_file_actions_adddup2(&files, child, STDOUT_FILENO);
    if (!error) error = posix_spawn_file_actions_addopen(&files, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (!error) error = posix_spawn_file_actions_addclosefrom_np(&files, 3);
    posix_spawnattr_t attributes;
    if (!error) error = posix_spawnattr_init(&attributes);
    if (!error) {
        sigset_t mask, defaults;
        sigemptyset(&mask);
        sigemptyset(&defaults);
        sigaddset(&defaults, SIGCHLD);
        error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID |
                                         POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
        if (!error) error = posix_spawnattr_setsigmask(&attributes, &mask);
        if (!error) error = posix_spawnattr_setsigdefault(&attributes, &defaults);
        pid_t pid = -1;
        if (!error) error = posix_spawn(&pid, arguments[0], &files, &attributes, arguments, environment);
        if (!error && out_pid) *out_pid = pid;
        posix_spawnattr_destroy(&attributes);
    }
    posix_spawn_file_actions_destroy(&files);
    if (error) goto fail;
    close(child);
    return parent;
fail:
    close(parent);
    close(child);
    return -1;
}

static int launch(char *const arguments[], char *const environment[])
{
    return launch_with_pid(arguments, environment, NULL);
}

static uint32_t read_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 255u);
    p[1] = (unsigned char)((v >> 8) & 255u);
    p[2] = (unsigned char)((v >> 16) & 255u);
    p[3] = (unsigned char)((v >> 24) & 255u);
}

static bool daemon_ensure(const char *manager)
{
    daemon_check_fork();
    if (!manager || manager[0] != '/' || strlen(manager) >= sizeof daemon_manager) return false;
    if (daemon_fd >= 0 && strcmp(daemon_manager, manager) == 0) return true;
    if (daemon_fd >= 0) daemon_close_fd();
    char *argv[] = {(char *)manager, "__editor-daemon", NULL};
    char xdg_cache[4096], xdg_state[4096], xdg_config[4096];
    char *env[4] = {NULL, NULL, NULL, NULL};
    size_t env_count = 0;
    const char *cache = get_string_value("XDG_CACHE_HOME");
    if (cache && cache[0] == '/' && strlen(cache) + 16u < sizeof xdg_cache) {
        snprintf(xdg_cache, sizeof xdg_cache, "XDG_CACHE_HOME=%s", cache);
        env[env_count++] = xdg_cache;
    }
    const char *state = get_string_value("XDG_STATE_HOME");
    if (state && state[0] == '/' && strlen(state) + 16u < sizeof xdg_state) {
        snprintf(xdg_state, sizeof xdg_state, "XDG_STATE_HOME=%s", state);
        env[env_count++] = xdg_state;
    }
    const char *config = get_string_value("XDG_CONFIG_HOME");
    if (config && config[0] == '/' && strlen(config) + 17u < sizeof xdg_config) {
        snprintf(xdg_config, sizeof xdg_config, "XDG_CONFIG_HOME=%s", config);
        env[env_count++] = xdg_config;
    }
    pid_t pid = -1;
    int fd = launch_with_pid(argv, env, &pid);
    if (fd < 0) return false;
    daemon_fd = fd;
    daemon_pid = pid;
    daemon_owner_pid = getpid();
    daemon_rx_used = 0;
    snprintf(daemon_manager, sizeof daemon_manager, "%s", manager);
    return true;
}

static void daemon_drain(void)
{
    daemon_check_fork();
    if (daemon_fd < 0) return;
    for (;;) {
        while (daemon_rx_used < sizeof daemon_rx) {
            ssize_t count = read(daemon_fd, daemon_rx + daemon_rx_used, sizeof daemon_rx - daemon_rx_used);
            if (count > 0) {
                daemon_rx_used += (size_t)count;
            } else if (count == 0) {
                daemon_close_fd();
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                break;
            } else {
                daemon_close_fd();
                break;
            }
        }
        bool progress = false;
        while (daemon_rx_used >= DAEMON_HEADER_LEN) {
            uint32_t payload_len = read_le32(daemon_rx);
            uint32_t req_id = read_le32(daemon_rx + 4);
            unsigned char ch_id = daemon_rx[8];
            unsigned char status = daemon_rx[9];
            if (payload_len > DAEMON_MAX_PAYLOAD) {
                daemon_close_fd();
                return;
            }
            size_t total = DAEMON_HEADER_LEN + (size_t)payload_len;
            if (daemon_rx_used < total) break;
            if (ch_id < sizeof path_channels / sizeof *path_channels) {
                struct path_channel *ch = &path_channels[ch_id];
                if (ch->pending && !ch->cancelled && ch->req_id == req_id) {
                    if (payload_len < ch->capacity) {
                        memcpy(ch->data, daemon_rx + DAEMON_HEADER_LEN, payload_len);
                        ch->used = payload_len;
                        ch->status = status;
                    } else {
                        ch->used = 0;
                        ch->status = 1;
                    }
                    ch->ready = true;
                }
            }
            size_t rem = daemon_rx_used - total;
            if (rem) memmove(daemon_rx, daemon_rx + total, rem);
            daemon_rx_used = rem;
            progress = true;
        }
        if (!progress || daemon_fd < 0) break;
    }
}

static bool daemon_send_all(const unsigned char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(daemon_fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = {.fd = daemon_fd, .events = POLLOUT};
            if (poll(&p, 1, 50) <= 0) return false;
        } else {
            return false;
        }
    }
    return true;
}

static void daemon_send_cancel(uint32_t req_id)
{
    if (daemon_fd < 0) return;
    unsigned char frame[11];
    write_le32(frame, 7u);
    write_le32(frame + 4, req_id);
    frame[8] = (unsigned char)DAEMON_CHANNEL_CANCEL;
    frame[9] = 0;
    frame[10] = 0;
    (void)send(daemon_fd, frame, sizeof frame, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static int daemon_dispatch(enum binit_path_channel index, const char *manager,
                           const char *payload, size_t payload_len)
{
    if (!manager || manager[0] != '/' || payload_len > 60000u) return -1;
    char cwd_buf[4096];
    const char *cwd = get_string_value("PWD");
    if (!cwd || cwd[0] != '/') {
        cwd = getcwd(cwd_buf, sizeof cwd_buf);
        if (!cwd) cwd = "";
    }
    size_t cwd_len = strnlen(cwd, 4095);
    size_t body_len = 7u + cwd_len + payload_len;
    if (body_len > DAEMON_MAX_PAYLOAD) return -1;

    static unsigned char tx[4u + DAEMON_MAX_PAYLOAD];
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!daemon_ensure(manager)) return -1;
        daemon_drain();
        if (daemon_fd < 0) continue;
        if (++daemon_next_req_id == 0) ++daemon_next_req_id;
        uint32_t req_id = daemon_next_req_id;
        write_le32(tx, (uint32_t)body_len);
        write_le32(tx + 4, req_id);
        tx[8] = (unsigned char)index;
        tx[9] = (unsigned char)(cwd_len & 255u);
        tx[10] = (unsigned char)((cwd_len >> 8) & 255u);
        memcpy(tx + 11, cwd, cwd_len);
        memcpy(tx + 11 + cwd_len, payload, payload_len);
        if (daemon_send_all(tx, 4u + body_len)) {
            struct path_channel *ch = &path_channels[index];
            ch->req_id = req_id;
            ch->pending = true;
            ch->ready = false;
            ch->cancelled = false;
            ch->status = 0;
            ch->used = 0;
            /* An RPC is answered before control returns, possibly inside a picker with its own reader. */
            if (index != BINIT_PATH_RPC) set_input_hook(true);
            return 0;
        }
        daemon_close_fd();
    }
    return -1;
}

void binit_path_worker_close(enum binit_path_channel index)
{
    struct path_channel *channel = &path_channels[index];
    channel->pending = false;
    channel->ready = false;
    channel->cancelled = false;
    channel->used = 0;
    update_input_hook();
}

/* A held channel survives the cancel that every key press sends, until the holder releases it. */
void binit_path_worker_hold(enum binit_path_channel index, bool held)
{
    path_channels[index].held = held;
}

void binit_path_worker_cancel(enum binit_path_channel index)
{
    struct path_channel *channel = &path_channels[index];
    daemon_check_fork();
    if (channel->pending && !channel->ready && !channel->cancelled) daemon_send_cancel(channel->req_id);
    binit_path_worker_close(index);
}

int binit_path_worker_start(enum binit_path_channel index, const char *manager, const char *request, size_t size)
{
    if (!request || size < 2u || !rl_getc_function) return -1;
    /* Callers pass [2-byte legacy length][payload]; unwrap the payload for the daemon frame. */
    return daemon_dispatch(index, manager, request + 2u, size - 2u);
}

bool binit_path_worker_in_flight(enum binit_path_channel index)
{
    const struct path_channel *channel = &path_channels[index];
    return channel->pending && !channel->ready && !channel->cancelled && daemon_fd >= 0 &&
           daemon_owner_pid == getpid();
}

/* Wait for keyboard input or a reply to an editor request, whichever comes first.
   Readline's own wait watches only the terminal, so a reply would otherwise sit in
   the socket until the next keyboard timeout. Returns 1 when a reply became ready. */
int binit_path_worker_wait_reply(int ms)
{
    daemon_check_fork();
    ensure_slots_init();
    bool waiting = false;
    for (size_t i = 0; i < sizeof path_channels / sizeof *path_channels; ++i)
        waiting |= i != BINIT_PATH_RPC && binit_path_worker_in_flight((enum binit_path_channel)i);
    struct pollfd events[2u + PROMPT_SLOTS];
    struct prompt_slot *watched[2u + PROMPT_SLOTS] = {0};
    nfds_t count = 0;
    if (!rl_instream || rl_pending_input || ms <= 0) return 0;
    events[count++] = (struct pollfd){.fd = fileno(rl_instream), .events = POLLIN};
    if (waiting) events[count++] = (struct pollfd){.fd = daemon_fd, .events = POLLIN};
    for (size_t i = 0; i < PROMPT_SLOTS; ++i) {
        struct prompt_slot *slot = &prompt_slots[i];
        if (!slot->notify || slot->connection < 0 || slot->cancelled) continue;
        watched[count] = slot;
        events[count++] = (struct pollfd){.fd = slot->connection, .events = POLLIN};
    }
    if (count == 1) return 0;
    int saved_errno = errno;
    int ready = 0;
    if (poll(events, count, ms) > 0 && !events[0].revents) {
        for (nfds_t i = 1; i < count; ++i) {
            if (!events[i].revents) continue;
            if (watched[i]) {
                collect_slot(watched[i]);
                ready |= watched[i]->connection < 0;
            } else {
                daemon_drain();
                for (size_t j = 0; j < sizeof path_channels / sizeof *path_channels; ++j)
                    ready |= path_channels[j].pending && path_channels[j].ready;
            }
        }
    }
    errno = saved_errno;
    return ready;
}

int binit_path_worker_fd(enum binit_path_channel index)
{
    (void)index;
    daemon_check_fork();
    return daemon_fd;
}

int binit_path_worker_take(enum binit_path_channel index, char *result, size_t size, size_t *length)
{
    struct path_channel *channel = &path_channels[index];
    if (!channel->pending || !result || !length) return -1;
    daemon_drain();
    if (channel->cancelled) {
        binit_path_worker_close(index);
        return -2;
    }
    if (!channel->ready) {
        if (daemon_fd < 0) {
            binit_path_worker_close(index);
            return -1;
        }
        return 0;
    }
    bool valid = channel->status == 0 && channel->used <= size;
    if (valid) {
        if (channel->used) memcpy(result, channel->data, channel->used);
        *length = channel->used;
    }
    binit_path_worker_close(index);
    return valid ? 1 : -1;
}

#define STOP_WAIT_MS 50

static struct timespec deadline_after(long milliseconds)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += milliseconds / 1000;
    deadline.tv_nsec += (milliseconds % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    return deadline;
}

static long milliseconds_left(const struct timespec *deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (deadline->tv_sec - now.tv_sec) * 1000L + (deadline->tv_nsec - now.tv_nsec) / 1000000L;
}

int binit_daemon_rpc(const char *manager, const char *payload, size_t payload_size,
                     char *reply, size_t reply_cap, size_t *reply_len, int timeout_ms)
{
    if (!reply || !reply_cap || !reply_len) return -1;
    *reply_len = 0;
    if (daemon_dispatch(BINIT_PATH_RPC, manager, payload, payload_size) < 0) return -1;
    struct timespec deadline = deadline_after(timeout_ms > 0 ? timeout_ms : 100);
    for (;;) {
        int status = binit_path_worker_take(BINIT_PATH_RPC, reply, reply_cap - 1u, reply_len);
        if (status != 0) {
            if (status > 0) reply[*reply_len] = '\0';
            return status > 0 ? 0 : -1;
        }
        long left = milliseconds_left(&deadline);
        int fd = binit_path_worker_fd(BINIT_PATH_RPC);
        if (left <= 0 || fd < 0) {
            binit_path_worker_close(BINIT_PATH_RPC);
            return -1;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, (int)(left < 20 ? left : 20)) < 0 && errno != EINTR) {
            binit_path_worker_close(BINIT_PATH_RPC);
            return -1;
        }
    }
}

static bool hold_input(int input, struct termios *saved)
{
    if (input < 0 || !isatty(input) || tcgetpgrp(input) != getpgrp() || tcgetattr(input, saved) != 0 ||
        !(saved->c_lflag & ICANON)) return false;
    struct termios held = *saved;
    held.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    held.c_iflag &= ~(tcflag_t)(ICRNL | INLCR);
    held.c_cc[VMIN] = 1;
    held.c_cc[VTIME] = 0;
    return tcsetattr(input, TCSANOW, &held) == 0;
}

static void await_slot(struct prompt_slot *slot, const struct timespec *deadline, bool stop_on_input)
{
    collect_slot(slot);
    if (!slot_running(slot)) return;
    int input = fileno(rl_instream ? rl_instream : stdin);
    struct termios saved;
    bool held = hold_input(input, &saved);
    while (slot_running(slot) && !interrupt_state && !terminating_signal) {
        long left = milliseconds_left(deadline);
        if (left <= 0) break;
        struct pollfd watched[2] = {{slot->daemon ? daemon_fd : slot->connection, POLLIN, 0}, {input, POLLIN, 0}};
        if (poll(watched, stop_on_input ? 2 : 1, (int)left) < 0 && errno != EINTR) break;
        if (stop_on_input && watched[1].revents) break;
        if (watched[0].revents) collect_slot(slot);
        if (stop_on_input && slot->cancelled) break;
    }
    if (held) (void)tcsetattr(input, TCSANOW, &saved);
}

static bool parse_slot_arg(WORD_LIST **args, const char **slot_name)
{
    if (*args && strcmp((*args)->word->word, "--slot") == 0) {
        if (!(*args)->next) return false;
        *slot_name = (*args)->next->word->word;
        if (!valid_slot_name(*slot_name)) return false;
        *args = (*args)->next->next;
    }
    return true;
}

/* Sends the shell's Git environment to the daemon's status scan for this slot. */
static int start_status(struct prompt_slot *slot, const char *manager)
{
    static char payload[DAEMON_MAX_PAYLOAD - 8192u];
    size_t size = 0;
    maybe_make_export_env();
    for (char **entry = export_env; entry && *entry; ++entry) {
        const char *text = *entry;
        if (strncmp(text, "GIT_", 4) != 0 && strncmp(text, "PATH=", 5) != 0 && strncmp(text, "HOME=", 5) != 0 &&
            strncmp(text, "XDG_CONFIG_HOME=", 16) != 0) continue;
        size_t length = strlen(text) + 1u;
        if (length > sizeof payload - size) return EXECUTION_FAILURE;
        memcpy(payload + size, text, length);
        size += length;
    }
    slot->directory = strdup(value("PWD"));
    slot->generation = strdup(value("__binit_generation_dir"));
    if (!slot->directory || !slot->generation || stat(".", &slot->cwd) != 0 ||
        daemon_dispatch(BINIT_PATH_GIT_STATUS, manager, payload, size) < 0) {
        close_slot(slot);
        return EXECUTION_FAILURE;
    }
    slot->daemon = true;
    slot->req_id = path_channels[BINIT_PATH_GIT_STATUS].req_id;
    set_input_hook(true);
    return EXECUTION_SUCCESS;
}

static int start(WORD_LIST *arguments, const char *slot_name)
{
    if (!parse_slot_arg(&arguments, &slot_name)) return EX_USAGE;
    struct prompt_slot *slot = find_slot(slot_name, true);
    if (!slot) return EXECUTION_FAILURE;
    bool status = arguments && strcmp(arguments->word->word, "--git-status") == 0;
    if (status) arguments = arguments->next;
    if (!interactive_shell || !rl_getc_function || !arguments || arguments->word->word[0] != '/' ||
        (status ? arguments->next != NULL : !arguments->next || arguments->next->word->word[0] != '/'))
        return EXECUTION_FAILURE;
    collect_slot(slot);
    if (slot->command_number >= 0 && slot->command_number != current_command_number) {
        /* A notified scan from before the last command can only describe the old state, and
           nothing takes its result once the command ran. */
        if (slot->connection >= 0 && !slot->cancelled) {
            (void)shutdown(slot->connection, SHUT_WR);
            slot->cancelled = true;
        } else if (slot->connection < 0) {
            close_slot(slot);
        }
    }
    if (slot_running(slot) && slot->cancelled) {
        struct timespec deadline = deadline_after(STOP_WAIT_MS);
        await_slot(slot, &deadline, false);
    }
    if (slot_running(slot) || slot->ready) return EXECUTION_FAILURE;
    close_slot(slot);
    if (status) return start_status(slot, arguments->word->word);
    char *argv[ARGUMENT_LIMIT + 1u] = {arguments->word->word, "__prompt-worker"};
    size_t count = 2, size = 0;
    if (!append_size(&size, argv[0])) return EXECUTION_FAILURE;
    for (WORD_LIST *word = arguments->next; word; word = word->next) {
        if (count == ARGUMENT_LIMIT || !append_size(&size, word->word->word)) return EXECUTION_FAILURE;
        argv[count++] = word->word->word;
    }
    maybe_make_export_env();
    count = 0;
    for (char **entry = export_env; entry && *entry; ++entry) {
        if (!allowed(*entry)) continue;
        if (!append_size(&size, *entry)) return EXECUTION_FAILURE;
        ++count;
    }
    char **environment = (char **)calloc(count + 1u, sizeof(*environment));
    if (!environment) return EXECUTION_FAILURE;
    size_t index = 0;
    for (char **entry = export_env; entry && *entry; ++entry) {
        if (!allowed(*entry)) continue;
        if (index >= count) {
            free((void *)environment);
            return EXECUTION_FAILURE;
        }
        environment[index++] = *entry;
    }
    slot->directory = strdup(value("PWD"));
    slot->generation = strdup(value("__binit_generation_dir"));
    if (slot->directory && slot->generation && stat(".", &slot->cwd) == 0)
        slot->connection = launch(argv, environment);
    free((void *)environment);
    if (slot->connection < 0) {
        close_slot(slot);
        return EXECUTION_FAILURE;
    }
    set_input_hook(true);
    return EXECUTION_SUCCESS;
}

static int await(WORD_LIST *arguments, const char *slot_name)
{
    if (!parse_slot_arg(&arguments, &slot_name) || !arguments || arguments->next) return EX_USAGE;
    struct prompt_slot *slot = find_slot(slot_name, false);
    const char *text = arguments->word->word;
    char *end = NULL;
    errno = 0;
    long milliseconds = strtol(text, &end, 10);
    if (!*text || *end || errno || strspn(text, "0123456789") != strlen(text) || milliseconds > 1000) return EX_USAGE;
    if (!slot) return EXECUTION_FAILURE;
    struct timespec deadline = deadline_after(milliseconds);
    if (!slot->cancelled) await_slot(slot, &deadline, true);
    return slot->ready ? EXECUTION_SUCCESS : EXECUTION_FAILURE;
}

static int take(WORD_LIST *arguments, const char *slot_name)
{
    if (!parse_slot_arg(&arguments, &slot_name) || !arguments || arguments->next) return EX_USAGE;
    struct prompt_slot *slot = find_slot(slot_name, false);
    const char *name = arguments->word->word;
    bool named = strncmp(name, "__binit_", 8) == 0 && legal_identifier(name);
    SHELL_VAR *target = named ? find_variable_noref(name) : NULL;
    if (!slot) return named ? EXECUTION_FAILURE : EX_USAGE;
    if (slot_running(slot) && !slot->cancelled) {
        collect_slot(slot);
        if (slot->connection >= 0) {
            (void)shutdown(slot->connection, SHUT_WR);
            slot->cancelled = true;
        } else if (slot->daemon) {
            close_slot(slot);
        }
    }
    collect_slot(slot);
    if (!target || readonly_p(target) || noassign_p(target) || nameref_p(target) ||
        integer_p(target) || array_p(target) || assoc_p(target) || specialvar_p(target)) {
        if (slot->connection < 0) close_slot(slot);
        return named ? EXECUTION_FAILURE : EX_USAGE;
    }
    if (slot->connection >= 0) return EXECUTION_FAILURE;
    int status = EXECUTION_FAILURE;
    struct stat current;
    bool same_command = slot->command_number < 0 || slot->command_number == current_command_number;
    if (slot->ready && same_command && strcmp(value("PWD"), slot->directory) == 0 &&
        strcmp(value("__binit_generation_dir"), slot->generation) == 0 &&
        stat(".", &current) == 0 && current.st_dev == slot->cwd.st_dev && current.st_ino == slot->cwd.st_ino &&
        bind_variable(name, slot->data, 0)) status = EXECUTION_SUCCESS;
    close_slot(slot);
    return status;
}

static int notify(WORD_LIST *arguments, const char *slot_name)
{
    if (!parse_slot_arg(&arguments, &slot_name) || !arguments || arguments->next) return EX_USAGE;
    const char *callback = arguments->word->word, *owner = get_string_value("__binit_callback_owner");
    if (!legal_identifier(callback) || strlen(callback) >= sizeof prompt_slots[0].callback) return EX_USAGE;
    /* The callback runs as the plugin whose prompt hook armed it. */
    if (!owner || !*owner || strlen(owner) >= sizeof prompt_slots[0].owner ||
        strspn(owner, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(owner))
        return EXECUTION_FAILURE;
    struct prompt_slot *slot = find_slot(slot_name, false);
    if (!slot) return EXECUTION_FAILURE;
    collect_slot(slot);
    if ((!slot_running(slot) && !slot->ready) || slot->cancelled) return EXECUTION_FAILURE;
    snprintf(slot->callback, sizeof slot->callback, "%s", callback);
    snprintf(slot->owner, sizeof slot->owner, "%s", owner);
    slot->command_number = current_command_number;
    slot->notify = true;
    binit_ed_prompt_notice_armed();
    return EXECUTION_SUCCESS;
}

int binit_prompt_worker(WORD_LIST *arguments)
{
    const char *slot_name = "default";
    if (!parse_slot_arg(&arguments, &slot_name) || !arguments) return EX_USAGE;
    const char *action = arguments->word->word;
    WORD_LIST *options = arguments->next;
    if (strcmp(action, "available") == 0 && !options) return EXECUTION_SUCCESS;
    if (strcmp(action, "start") == 0) return start(options, slot_name);
    if (strcmp(action, "take") == 0) return take(options, slot_name);
    if (strcmp(action, "wait") == 0) return await(options, slot_name);
    if (strcmp(action, "notify") == 0) return notify(options, slot_name);
    return EX_USAGE;
}

#include "highlight.h"
#include "shell_parse.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <tree_sitter/api.h>

extern const TSLanguage *tree_sitter_bash(void);
static TSParser *parser;
static TSTree *previous;
static char *previous_line;
static uint32_t previous_length;

struct bracket {
    uint16_t start;
    uint8_t width;
    char kind;
};

struct decoration {
    struct binit_highlight_tokens *tokens;
    binit_highlight_alias_fn alias;
    const char *extra_subcommands;
    size_t cursor, depth, overflow;
    struct bracket brackets[128];
    struct bracket opening, closing;
};

struct cli_schema {
    const char *cmd;
    const char *const *valued_opts;
    const char *const *subs;
    bool dynamic;
};

/* Where a simple command's words stand: before `--`, after a subcommand CLI (whose first non-option
   word is a subcommand), or after a precommand whose command word has not come yet. */
struct command_state {
    bool options, sub_pending, sub_value, pre_value;
    const struct cli_schema *schema;
    const struct binit_precommand *pre;
    char cmd_name[32];
    unsigned char positionals;
};

static TSPoint point_at(const char *line, uint32_t length)
{
    TSPoint point = {0, 0};
    for (uint32_t i = 0; i < length; ++i) {
        if (line[i] == '\n') {++point.row; point.column = 0;}
        else ++point.column;
    }
    return point;
}

void binit_highlight_clear(void)
{
    if (previous) ts_tree_delete(previous);
    if (parser) ts_parser_delete(parser);
    free(previous_line);
    previous = NULL;
    parser = NULL;
    previous_line = NULL;
    previous_length = 0;
}

static uint8_t node_color(const char *type)
{
    if (!strcmp(type, "comment")) return 1;
    if (!strcmp(type, "string") || !strcmp(type, "raw_string") || !strcmp(type, "heredoc_body") ||
        !strcmp(type, "ansi_c_string") || !strcmp(type, "translated_string")) return 2;
    if (!strcmp(type, "command_name")) return 3;
    if (!strcmp(type, "variable_name")) return 4;
    const char *keywords[] = {"case", "do", "done", "elif", "else", "esac", "fi", "for", "function", "if", "in", "select", "then", "until", "while"};
    for (size_t i = 0; i < sizeof(keywords) / sizeof(*keywords); ++i)
        if (!strcmp(type, keywords[i])) return 5;
    return 0;
}

static bool same(const char *left, const char *right)
{
    return strcmp(left, right) == 0;
}

static void range(TSNode node, uint8_t color, uint8_t *colors, uint32_t length)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    if (start < end && end <= length) memset(colors + start, color, end - start);
}

static void token(struct decoration *extra, TSNode node, enum binit_highlight_role role)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    struct binit_highlight_tokens *tokens = extra->tokens;
    if (tokens->count == BINIT_HIGHLIGHT_TOKENS || start >= end || end > BINIT_HIGHLIGHT_LIMIT) return;
    struct binit_highlight_token *item = &tokens->items[tokens->count++];
    item->start = (uint16_t)start;
    item->end = (uint16_t)end;
    item->role = role;
    item->command[0] = '\0';
}

static void subcommand_token(struct decoration *extra, TSNode node, const char *cmd)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    struct binit_highlight_tokens *tokens = extra->tokens;
    if (tokens->count == BINIT_HIGHLIGHT_TOKENS || start >= end || end > BINIT_HIGHLIGHT_LIMIT || !cmd || !*cmd)
        return;
    struct binit_highlight_token *item = &tokens->items[tokens->count++];
    item->start = (uint16_t)start;
    item->end = (uint16_t)end;
    item->role = HL_SUBCOMMAND_NAME;
    size_t len = strlen(cmd);
    if (len >= sizeof item->command) len = sizeof item->command - 1u;
    memcpy(item->command, cmd, len);
    item->command[len] = '\0';
}

static void delimiters(struct decoration *extra, TSNode node)
{
    const char *type = ts_node_type(node);
    static const char *pairs[][2] = {{"(", ")"}, {"[", "]"}, {"{", "}"}, {"[[", "]]"}, {"((", "))"}};
    for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); ++i) {
        bool opens = same(type, pairs[i][0]);
        if (i == 0)
            opens = opens || same(type, "$(") || same(type, "<(") || same(type, ">(");
        if (i == 2) opens = opens || same(type, "${");
        if (!opens && !same(type, pairs[i][1])) continue;
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        if (start >= end || end > BINIT_HIGHLIGHT_LIMIT || end - start > 2) return;
        struct bracket here = {(uint16_t)start, (uint8_t)(end - start), (char)i};
        if (opens) {
            if (extra->depth == sizeof(extra->brackets) / sizeof(*extra->brackets)) ++extra->overflow;
            else extra->brackets[extra->depth++] = here;
        } else if (extra->overflow) {
            --extra->overflow;
        } else if (extra->depth) {
            struct bracket previous_bracket = extra->brackets[--extra->depth];
            size_t cursor = extra->cursor;
            if (previous_bracket.kind == here.kind &&
                ((cursor >= start && cursor <= end) ||
                 (cursor >= previous_bracket.start && cursor <= (size_t)previous_bracket.start + previous_bracket.width))) {
                extra->opening = previous_bracket;
                extra->closing = here;
            }
        }
        return;
    }
}

static bool word_equals(TSNode node, const char *line, const char *word)
{
    uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
    return end >= start && strlen(word) == end - start && memcmp(line + start, word, end - start) == 0;
}

static bool text_equals(const char *text, size_t length, const char *word)
{
    return strlen(word) == length && memcmp(text, word, length) == 0;
}

static const char *const opt_none[] = {NULL};
static const char *const opt_git[] = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--super-prefix", "--config-env", NULL};
static const char *const opt_docker[] = {"-H", "--host", "-c", "--context", "--config", "-l", "--log-level", NULL};
static const char *const opt_kubectl[] = {"-n", "--namespace", "--context", "--kubeconfig", "--cluster", "--user", "-s", "--server", NULL};
static const char *const opt_cargo[] = {"-C", "--config", "--manifest-path", "--target-dir", "--color", NULL};
static const char *const opt_systemctl[] = {"-H", "--host", "-M", "--machine", "--root", "-t", "--type", "-p", "--property", NULL};
static const char *const opt_gh[] = {"-R", "--repo", NULL};
static const char *const opt_tmux[] = {"-f", "-L", "-S", "-T", "-c", NULL};
static const char *const opt_jj[] = {"-R", "--repository", "--config", "--config-file", "--color", NULL};
static const char *const opt_binit[] = {"--state", NULL};
static const char *const opt_uv[] = {"--directory", "--project", "--python", "--cache-dir", "--config-file", NULL};
static const char *const opt_aws[] = {"--profile", "--region", "--output", "--endpoint-url", NULL};
static const char *const opt_helm[] = {"-n", "--namespace", "--kube-context", "--kubeconfig", NULL};
static const char *const opt_virsh[] = {"-c", "--connect", NULL};
static const char *const opt_nix[] = {"--option", "--extra-experimental-features", NULL};

static const char *const sub_git[] = {
    "add", "am", "apply", "archive", "backfill", "bisect", "blame", "branch", "bundle", "cat-file",
    "checkout", "cherry", "cherry-pick", "clean", "clone", "commit", "config", "describe", "diff",
    "difftool", "fetch", "format-patch", "fsck", "gc", "grep", "help", "init", "lfs", "log",
    "ls-files", "ls-remote", "ls-tree", "maintenance", "merge", "mergetool", "mv", "notes", "prune",
    "pull", "push", "range-diff", "rebase", "reflog", "remote", "reset", "restore", "rev-list",
    "rev-parse", "revert", "rm", "shortlog", "show", "sparse-checkout", "stash", "status",
    "submodule", "switch", "tag", "version", "worktree", NULL
};
static const char *const sub_docker[] = {
    "attach", "build", "builder", "buildx", "commit", "compose", "config", "container", "context",
    "cp", "create", "diff", "events", "exec", "export", "history", "image", "images", "import",
    "info", "inspect", "kill", "load", "login", "logout", "logs", "manifest", "network", "node",
    "pause", "plugin", "pod", "port", "ps", "pull", "push", "rename", "restart", "rm", "rmi",
    "run", "save", "search", "secret", "service", "stack", "start", "stats", "stop", "swarm",
    "system", "tag", "top", "unpause", "update", "version", "volume", "wait", NULL
};
static const char *const sub_kubectl[] = {
    "annotate", "api-resources", "api-versions", "apply", "attach", "auth", "autoscale",
    "certificate", "cluster-info", "completion", "config", "cordon", "cp", "create", "debug",
    "delete", "describe", "diff", "drain", "edit", "events", "exec", "explain", "expose", "get",
    "kustomize", "label", "logs", "options", "patch", "plugin", "port-forward", "proxy", "replace",
    "rollout", "run", "scale", "set", "taint", "top", "uncordon", "version", "wait", NULL
};
static const char *const sub_cargo[] = {
    "add", "bench", "build", "check", "clean", "clippy", "doc", "fetch", "fix", "fmt", "generate-lockfile",
    "info", "init", "install", "locate-project", "login", "logout", "metadata", "miri", "new",
    "owner", "package", "pkgid", "publish", "read-manifest", "remove", "report", "run", "rustc",
    "rustdoc", "search", "test", "tree", "uninstall", "update", "vendor", "verify-project",
    "version", "yank", NULL
};
static const char *const sub_systemctl[] = {
    "add-requires", "add-wants", "cancel", "cat", "clean", "condrestart", "daemon-reexec",
    "daemon-reload", "default", "disable", "edit", "emergency", "enable", "freeze", "halt",
    "help", "hibernate", "hybrid-sleep", "is-active", "is-enabled", "is-failed", "is-system-running",
    "isolate", "kexec", "kill", "link", "list-automounts", "list-dependencies", "list-jobs",
    "list-machines", "list-paths", "list-sockets", "list-timers", "list-unit-files", "list-units",
    "mask", "poweroff", "preset", "preset-all", "reboot", "reenable", "reload", "reload-or-restart",
    "rescue", "reset-failed", "restart", "revert", "service-log-level", "set-default",
    "set-environment", "set-property", "show", "show-environment", "start", "status", "stop",
    "suspend", "switch-root", "thaw", "try-reload-or-restart", "try-restart", "unmask",
    "unset-environment", "whoami", NULL
};
static const char *const sub_gh[] = {
    "alias", "api", "attestation", "auth", "browse", "cache", "codespace", "completion", "config",
    "extension", "gist", "gpg-key", "issue", "label", "org", "pr", "preview", "project", "release",
    "repo", "ruleset", "run", "search", "secret", "ssh-key", "status", "variable", "workflow", NULL
};
static const char *const sub_tmux[] = {
    "attach", "attach-session", "bind-key", "capture-pane", "choose-buffer", "choose-client",
    "choose-tree", "clear-history", "command-prompt", "confirm-before", "copy-mode", "detach",
    "detach-client", "display-message", "display-popup", "find-window", "has-session",
    "join-pane", "kill-pane", "kill-server", "kill-session", "kill-window", "last-pane",
    "last-window", "list-buffers", "list-clients", "list-commands", "list-keys", "list-panes",
    "list-sessions", "list-windows", "ls", "move-pane", "move-window", "new", "new-session",
    "new-window", "next-layout", "next-window", "paste-buffer", "pipe-pane", "previous-window",
    "rename-session", "rename-window", "resize-pane", "respawn-pane", "rotate-window",
    "run-shell", "select-layout", "select-pane", "select-window", "send-keys", "set",
    "set-environment", "set-hook", "set-option", "set-window-option", "show", "show-environment",
    "show-options", "source-file", "split-window", "swap-pane", "swap-window", "switch-client",
    "unbind-key", NULL
};
static const char *const sub_apt[] = {
    "autoremove", "autopurge", "build-dep", "changelog", "check", "clean", "depends", "dist-upgrade",
    "download", "dselect-upgrade", "edit-sources", "full-upgrade", "install", "list", "policy",
    "purge", "rdepends", "reinstall", "remove", "satisfy", "search", "show", "showpkg", "source",
    "update", "upgrade", NULL
};
static const char *const sub_dnf[] = {
    "alias", "autoremove", "check", "check-update", "clean", "deplist", "distro-sync", "downgrade",
    "download", "group", "history", "info", "install", "list", "makecache", "mark", "module",
    "provides", "reinstall", "remove", "repoinfo", "repolist", "repoquery", "search", "shell",
    "swap", "system-upgrade", "update", "updateinfo", "upgrade", "upgrade-minimal", NULL
};
static const char *const sub_brew[] = {
    "analytics", "autoremove", "bundle", "cat", "cleanup", "commands", "config", "deps", "desc",
    "doctor", "edit", "fetch", "formula", "home", "info", "install", "leaves", "link", "list",
    "log", "migrate", "missing", "options", "outdated", "pin", "postinstall", "readall",
    "reinstall", "search", "services", "shellenv", "tap", "tap-info", "uninstall", "unlink",
    "unpin", "untap", "update", "upgrade", "uses", NULL
};
static const char *const sub_nix[] = {
    "build", "bundle", "config", "copy", "derivation", "develop", "doctor", "edit", "eval",
    "flake", "fmt", "hash", "help", "key", "log", "nar", "path-info", "print-dev-env", "profile",
    "realisation", "registry", "repl", "run", "search", "shell", "show-config", "store", "upgrade-nix",
    "why-depends", NULL
};
static const char *const sub_ip[] = {
    "addr", "address", "addrlabel", "fou", "gue", "ila", "ioam", "l2tp", "link", "macsec",
    "maddress", "monitor", "mptcp", "mroute", "mrule", "neighbour", "neigh", "netconf", "netns",
    "nexthop", "ntable", "route", "rule", "sr", "stats", "tap", "tcpmetrics", "token", "tunnel",
    "tuntap", "vrf", "xfrm", NULL
};
static const char *const sub_nmcli[] = {
    "agent", "c", "con", "connection", "d", "dev", "device", "g", "gen", "general", "help",
    "m", "mon", "monitor", "n", "net", "networking", "r", "rad", "radio", NULL
};
static const char *const sub_jj[] = {
    "abandon", "absorb", "backout", "bookmark", "branch", "commit", "config", "describe", "diff",
    "diffedit", "duplicate", "edit", "evolog", "file", "fix", "git", "help", "interdiff", "log",
    "metaedit", "new", "next", "op", "operation", "parallelize", "prev", "rebase", "resolve",
    "restore", "revert", "root", "show", "sign", "simplify-parents", "sparse", "split", "squash",
    "status", "tag", "undo", "unsign", "util", "version", "workspace", NULL
};
static const char *const sub_binit[] = {
    "add", "apply", "candidate", "completion", "completions", "config", "declare", "diagnose",
    "diff", "disable", "dispatch", "doctor", "editor", "emit", "enable", "extension", "help",
    "init", "inspect", "install", "jump", "load", "logs", "off", "on", "plugin", "plugins",
    "prepare", "profile", "project", "releases", "remove", "report", "rollback", "run", "shell",
    "status", "sync", "trust", "uninstall", "unload", "update", "why", NULL
};
static const char *const sub_rustup[] = {
    "check", "completions", "component", "default", "doc", "man", "override", "run", "self",
    "set", "show", "target", "toolchain", "update", "which", NULL
};
static const char *const sub_uv[] = {
    "add", "auth", "build", "cache", "export", "help", "init", "lock", "pip", "publish", "python",
    "remove", "run", "self", "sync", "tool", "tree", "venv", "version", NULL
};
static const char *const sub_npm[] = {
    "access", "add", "adduser", "audit", "bugs", "build", "cache", "ci", "completion", "config",
    "create", "dedupe", "deprecate", "diff", "dist-tag", "dlx", "docs", "doctor", "edit", "env",
    "exec", "explain", "explore", "fetch", "find-dupes", "fund", "help", "import", "info", "init",
    "install", "link", "list", "login", "logout", "ls", "outdated", "owner", "pack", "patch",
    "ping", "pkg", "prefix", "profile", "prune", "publish", "query", "rebuild", "remove", "repo",
    "restart", "root", "run", "search", "set", "setup", "shrinkwrap", "star", "stars", "start",
    "stop", "store", "team", "test", "token", "uninstall", "unpublish", "unstar", "update",
    "upgrade", "version", "view", "whoami", "why", NULL
};
static const char *const sub_pip[] = {
    "cache", "check", "completion", "config", "debug", "download", "freeze", "hash", "help",
    "index", "inspect", "install", "list", "lock", "search", "show", "uninstall", "wheel", NULL
};
static const char *const sub_go[] = {
    "bug", "build", "clean", "doc", "env", "fix", "fmt", "generate", "get", "help", "install",
    "list", "mod", "run", "telemetry", "test", "tool", "version", "vet", "work", NULL
};
static const char *const sub_aws[] = {
    "acm", "apigateway", "autoscaling", "bedrock", "cloudformation", "cloudfront", "cloudtrail",
    "cloudwatch", "codebuild", "codepipeline", "cognito-idp", "configure", "dynamodb", "ec2",
    "ecr", "ecs", "eks", "elasticache", "elb", "elbv2", "emr", "events", "glue", "help", "iam",
    "kinesis", "kms", "lambda", "logs", "organizations", "rds", "route53", "s3", "s3api",
    "sagemaker", "secretsmanager", "ses", "sns", "sqs", "ssm", "sso", "stepfunctions", "sts",
    "support", "wafv2", NULL
};
static const char *const sub_terraform[] = {
    "apply", "console", "destroy", "fmt", "force-unlock", "get", "graph", "import", "init",
    "login", "logout", "metadata", "modules", "output", "plan", "providers", "refresh", "show",
    "state", "taint", "test", "untaint", "validate", "version", "workspace", NULL
};
static const char *const sub_helm[] = {
    "completion", "create", "dependency", "env", "get", "help", "history", "install", "lint",
    "list", "package", "plugin", "pull", "push", "registry", "repo", "rollback", "search", "show",
    "status", "template", "test", "uninstall", "upgrade", "verify", "version", NULL
};
static const char *const sub_virsh[] = {
    "attach-device", "attach-disk", "attach-interface", "autostart", "blockcommit", "blockcopy",
    "blockpull", "capabilities", "console", "create", "define", "desc", "destroy", "detach-device",
    "detach-disk", "domblklist", "domifaddr", "dominfo", "domname", "domstate", "domstats",
    "dumpxml", "edit", "help", "list", "migrate", "net-create", "net-define", "net-destroy",
    "net-dumpxml", "net-edit", "net-info", "net-list", "net-start", "net-undefine", "nodeinfo",
    "pool-create", "pool-define", "pool-destroy", "pool-info", "pool-list", "pool-refresh",
    "pool-start", "reboot", "reset", "restore", "resume", "save", "setmaxmem", "setmem",
    "setvcpus", "shutdown", "snapshot-create", "snapshot-create-as", "snapshot-delete",
    "snapshot-list", "snapshot-revert", "start", "suspend", "undefine", "vcpuinfo", "version",
    "vol-create-as", "vol-delete", "vol-info", "vol-list", "vol-path", NULL
};
static const char *const sub_flatpak[] = {
    "build", "build-bundle", "build-commit-from", "build-export", "build-finish", "build-import-bundle",
    "build-init", "build-sign", "build-update-repo", "config", "create-usb", "document-export",
    "document-info", "document-list", "document-unexport", "documents", "enter", "history",
    "info", "install", "kill", "list", "make-current", "mask", "override", "permission-remove",
    "permission-reset", "permission-set", "permission-show", "permissions", "pin", "ps",
    "remote-add", "remote-delete", "remote-info", "remote-ls", "remote-modify", "remotes",
    "repair", "repo", "run", "search", "uninstall", "update", NULL
};

static const struct cli_schema cli_schemas[] = {
    {"git", opt_git, sub_git, true},
    {"docker", opt_docker, sub_docker, true},
    {"podman", opt_docker, sub_docker, true},
    {"kubectl", opt_kubectl, sub_kubectl, true},
    {"cargo", opt_cargo, sub_cargo, true},
    {"systemctl", opt_systemctl, sub_systemctl, false},
    {"gh", opt_gh, sub_gh, true},
    {"tmux", opt_tmux, sub_tmux, false},
    {"apt", opt_none, sub_apt, false},
    {"apt-get", opt_none, sub_apt, false},
    {"dnf", opt_none, sub_dnf, false},
    {"brew", opt_none, sub_brew, true},
    {"nix", opt_nix, sub_nix, true},
    {"ip", opt_none, sub_ip, false},
    {"nmcli", opt_none, sub_nmcli, false},
    {"jj", opt_jj, sub_jj, true},
    {"binit", opt_binit, sub_binit, false},
    {"rustup", opt_none, sub_rustup, false},
    {"uv", opt_uv, sub_uv, false},
    {"npm", opt_none, sub_npm, false},
    {"pnpm", opt_none, sub_npm, false},
    {"yarn", opt_none, sub_npm, false},
    {"pip", opt_none, sub_pip, false},
    {"pip3", opt_none, sub_pip, false},
    {"go", opt_none, sub_go, false},
    {"aws", opt_aws, sub_aws, false},
    {"terraform", opt_none, sub_terraform, false},
    {"tofu", opt_none, sub_terraform, false},
    {"helm", opt_helm, sub_helm, true},
    {"virsh", opt_virsh, sub_virsh, false},
    {"flatpak", opt_none, sub_flatpak, false},
};

static const struct cli_schema *find_cli_schema(const char *word, size_t length)
{
    for (size_t i = 0; i < sizeof cli_schemas / sizeof *cli_schemas; ++i)
        if (text_equals(word, length, cli_schemas[i].cmd)) return &cli_schemas[i];
    return NULL;
}

static bool schema_has_valued_opt(const struct cli_schema *schema, const char *word, size_t length)
{
    if (!schema) return false;
    for (size_t i = 0; schema->valued_opts[i]; ++i)
        if (text_equals(word, length, schema->valued_opts[i])) return true;
    return false;
}

static bool schema_has_subcommand(const struct cli_schema *schema, const char *word, size_t length)
{
    if (!schema) return false;
    for (size_t i = 0; schema->subs[i]; ++i)
        if (text_equals(word, length, schema->subs[i])) return true;
    return false;
}

/* Check user-supplied BINIT_SUBCOMMANDS ("cmd:sub1,sub2;cmd2:*" or "cmd=sub1,sub2"). */
static bool extra_has_command(const char *spec, const char *cmd, size_t cmd_len)
{
    if (!spec || !*spec) return false;
    for (const char *p = spec; *p;) {
        const char *semi = strchr(p, ';');
        const char *end = semi ? semi : p + strlen(p);
        const char *sep = memchr(p, ':', (size_t)(end - p));
        if (!sep) sep = memchr(p, '=', (size_t)(end - p));
        if (sep && (size_t)(sep - p) == cmd_len && memcmp(p, cmd, cmd_len) == 0) return true;
        p = semi ? semi + 1 : end;
    }
    return false;
}

static bool extra_has_subcommand(const char *spec, const char *cmd, const char *word, size_t length)
{
    if (!spec || !*spec || !cmd || !*cmd) return false;
    size_t cmd_len = strlen(cmd);
    for (const char *p = spec; *p;) {
        const char *semi = strchr(p, ';');
        const char *end = semi ? semi : p + strlen(p);
        const char *sep = memchr(p, ':', (size_t)(end - p));
        if (!sep) sep = memchr(p, '=', (size_t)(end - p));
        if (sep && (size_t)(sep - p) == cmd_len && memcmp(p, cmd, cmd_len) == 0) {
            for (const char *s = sep + 1; s < end;) {
                const char *comma = memchr(s, ',', (size_t)(end - s));
                const char *item_end = comma ? comma : end;
                size_t item_len = (size_t)(item_end - s);
                if ((item_len == 1 && s[0] == '*') ||
                    (item_len == length && memcmp(s, word, length) == 0))
                    return true;
                s = comma ? comma + 1 : end;
            }
        }
        p = semi ? semi + 1 : end;
    }
    return false;
}

static bool is_plain_subcommand_candidate(const char *word, size_t length)
{
    if (!length || length > 64) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)word[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '+'))
            return false;
    }
    return true;
}

/* Words Binit reads, in the order Bash reads them. */
enum word_kind {
    WORD_ARGUMENT, WORD_VALUE, WORD_OPTION, WORD_ASSIGNMENT,
    WORD_SUBCOMMAND, WORD_SUBCOMMAND_CANDIDATE, WORD_COMMAND
};

static void enter_command(struct command_state *, const char *, size_t, struct decoration *, unsigned int);

static enum word_kind next_word(struct command_state *state, const char *word, size_t length, bool plain,
                                struct decoration *extra, unsigned int depth)
{
    // A quoted word never starts with `-`; `--git-dir=$HOME` is still an option.
    bool option = state->options && length > 1 && word[0] == '-';
    if (state->sub_value || state->pre_value) {
        state->sub_value = state->pre_value = false;
        return WORD_VALUE;
    }
    if (option && text_equals(word, length, "--")) {
        state->options = false;
        return WORD_OPTION;
    }
    if (state->pre) {
        if (option) {
            if (length == 2 && strchr(state->pre->values, word[1])) state->pre_value = true;
            return WORD_OPTION;
        }
        if (state->pre->assignments && plain && binit_assignment_name(word, length)) return WORD_ASSIGNMENT;
        if (state->positionals < state->pre->positionals) {
            ++state->positionals;
            return WORD_ARGUMENT;
        }
        enter_command(state, word, length, extra, depth);
        return WORD_COMMAND;
    }
    if (option) {
        if (state->sub_pending && state->schema)
            state->sub_value = schema_has_valued_opt(state->schema, word, length);
        return WORD_OPTION;
    }
    if (state->sub_pending) {
        state->sub_pending = false;
        const char *extra_subs = extra ? extra->extra_subcommands : NULL;
        if (extra_has_subcommand(extra_subs, state->cmd_name, word, length) ||
            schema_has_subcommand(state->schema, word, length))
            return WORD_SUBCOMMAND;
        if (plain && state->schema && state->schema->dynamic && is_plain_subcommand_candidate(word, length))
            return WORD_SUBCOMMAND_CANDIDATE;
        return WORD_ARGUMENT;
    }
    return WORD_ARGUMENT;
}

/* Reads the words an alias expands to. Only those after its last separator form the command that the
   typed arguments join; the alias's own name at its start is the command itself, as Bash does not
   expand it again. */
static void alias_words(struct command_state *state, const char *name, size_t name_length, const char *value,
                        struct decoration *extra, unsigned int depth)
{
    const char *start = value;
    char quote = 0;
    for (const char *p = value; *p; ++p) {
        if (quote) {
            if (*p == quote) quote = 0;
            else if (*p == '\\' && quote == '"' && p[1]) ++p;
        } else if (*p == '\\' && p[1]) {
            ++p;
        } else if (*p == '\'' || *p == '"') {
            quote = *p;
        } else if (strchr(";|&\n(", *p)) {
            start = p + 1;
        }
    }
    bool first = true;
    for (const char *p = start; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        const char *word = p;
        quote = 0;
        bool plain = true;
        while (*p && (quote || (*p != ' ' && *p != '\t'))) {
            if (quote) {
                if (*p == quote) quote = 0;
            } else if (*p == '\'' || *p == '"' || *p == '$' || *p == '`') {
                plain = false;
                if (*p != '$' && *p != '`') quote = *p;
            } else if (*p == '\\' && p[1]) {
                ++p;
            }
            ++p;
        }
        size_t length = (size_t)(p - word);
        if (!first) {
            next_word(state, word, length, plain, extra, depth);
        } else if (!binit_assignment_name(word, length)) {
            first = false;
            if (length == name_length && !memcmp(word, name, length))
                enter_command(state, word, length, NULL, depth);
            else
                enter_command(state, word, length, extra, depth);
        }
    }
}

/* Starts reading the command named by a word. An alias is followed into the words it expands to, so
   after alias g='git' the word after `g` is a Git subcommand, and after alias up='sudo pacman -Syu'
   the words after `up` are pacman's arguments. */
static void enter_command(struct command_state *state, const char *word, size_t length,
                          struct decoration *extra, unsigned int depth)
{
    *state = (struct command_state){.options = true};
    const char *value = extra && extra->alias && depth < 8 ? extra->alias(word, length) : NULL;
    if (value) {
        alias_words(state, word, length, value, extra, depth + 1);
        return;
    }
    const char *base = word;
    size_t base_len = length;
    for (size_t i = 0; i < length; ++i) {
        if (word[i] == '/') {
            base = word + i + 1;
            base_len = length - i - 1;
        }
    }
    state->schema = find_cli_schema(base, base_len);
    const char *extra_subs = extra ? extra->extra_subcommands : NULL;
    if (state->schema || extra_has_command(extra_subs, base, base_len)) {
        state->sub_pending = true;
        size_t copy = base_len < sizeof state->cmd_name - 1u ? base_len : sizeof state->cmd_name - 1u;
        memcpy(state->cmd_name, base, copy);
        state->cmd_name[copy] = '\0';
    } else {
        state->pre = binit_find_precommand(word, length);
    }
}

static bool is_path(TSNode node)
{
    const char *type = ts_node_type(node);
    /* The grammar splits a word at a bracket; the lookup drops the ones that need expanding. */
    if (!same(type, "word") && !same(type, "raw_string") && !same(type, "string") && !same(type, "concatenation"))
        return false;
    if (same(type, "string") && ts_node_named_child_count(node) > 1) return false;
    return ts_node_start_byte(node) < ts_node_end_byte(node);
}

/* An argument is looked up as a path; the one being typed also counts while it begins an existing name. */
static void argument_token(struct decoration *extra, TSNode node)
{
    if (!is_path(node)) return;
    bool typing = extra->cursor == ts_node_end_byte(node);
    token(extra, node, typing ? HL_PARTIAL_NAME : HL_ARGUMENT_NAME);
}

static bool decorate_argument(TSNode child, const char *line, uint8_t *colors, uint32_t length,
                              struct decoration *extra, struct command_state *state)
{
    uint32_t at = ts_node_start_byte(child), end = ts_node_end_byte(child);
    if (at >= end || end > length) return false;
    switch (next_word(state, line + at, end - at, same(ts_node_type(child), "word"), extra, 0)) {
        case WORD_OPTION:
            range(child, HL_OPTION, colors, length);
            return true;
        case WORD_SUBCOMMAND:
            range(child, HL_SUBCOMMAND, colors, length);
            return true;
        case WORD_SUBCOMMAND_CANDIDATE:
            subcommand_token(extra, child, state->cmd_name);
            return true;
        case WORD_ASSIGNMENT:
            memset(colors + at, HL_VARIABLE, binit_assignment_name(line + at, end - at));
            return true;
        case WORD_COMMAND:
            range(child, HL_COMMAND, colors, length);
            token(extra, child, HL_COMMAND_NAME);
            return same(ts_node_type(child), "word");
        case WORD_VALUE:
        case WORD_ARGUMENT:
            break;
    }
    argument_token(extra, child);
    return false;
}

/* How a redirection uses its target: a file it reads, a file it writes, or another descriptor. */
enum redirect_kind { REDIRECT_OUTPUT, REDIRECT_INPUT, REDIRECT_DUPLICATE };

static enum redirect_kind redirect_kind(const char *operator)
{
    if (same(operator, "<") || same(operator, "<>")) return REDIRECT_INPUT;
    if (same(operator, ">&") || same(operator, "<&")) return REDIRECT_DUPLICATE;
    return REDIRECT_OUTPUT;
}

static int command_position(TSNode error, uint32_t index)
{
    if (!index) return 1;
    const char *before = ts_node_type(ts_node_child(error, index - 1));
    const char *starts[] = {"then", "do", "else", "elif", "if", "while", "until", ";", "|", "|&", "&&", "||", "&", "{", "(", "$("};
    for (size_t i = 0; i < sizeof(starts) / sizeof(*starts); ++i)
        if (!strcmp(before, starts[i])) return 1;
    return 0;
}

/* A quote without a later partner in the same ERROR is unterminated: the string runs to the ERROR end.
 * An unterminated single quote comes as a childless ERROR that starts with it. */
static void paint_unterminated_quote(TSNode error, const char *line, uint8_t *colors, uint32_t length)
{
    uint32_t count = ts_node_child_count(error), end = ts_node_end_byte(error);
    if (!count && end > ts_node_start_byte(error) && end <= length && line[ts_node_start_byte(error)] == '\'')
        memset(colors + ts_node_start_byte(error), 2, end - ts_node_start_byte(error));
    for (uint32_t i = 0; i < count; ++i) {
        const char *type = ts_node_type(ts_node_child(error, i));
        if (strcmp(type, "\"") != 0 && strcmp(type, "'") != 0) continue;
        uint32_t j = i + 1;
        while (j < count && strcmp(ts_node_type(ts_node_child(error, j)), type) != 0) ++j;
        if (j < count) {i = j; continue;}
        uint32_t start = ts_node_start_byte(ts_node_child(error, i));
        if (start <= end && end <= length) memset(colors + start, 2, end - start);
        return;
    }
}

static void paint(TSNode node, const char *line, uint8_t *colors, uint32_t length,
                  unsigned int depth, struct decoration *extra)
{
    if (depth > 128 || ts_node_is_missing(node)) return;
    int error = ts_node_is_error(node);
    const char *type = ts_node_type(node);
    uint32_t count = ts_node_child_count(node);
    bool command = extra && same(type, "command"), redirect = extra && same(type, "file_redirect");
    bool function = extra && same(type, "function_definition"), test = same(type, "test_command");
    bool operand = extra && (same(type, "unary_expression") || same(type, "binary_expression"));
    struct command_state state = {.options = true};
    enum redirect_kind target = REDIRECT_OUTPUT;
    const char *operator = "";
    if (error) paint_unterminated_quote(node, line, colors, length);
    else {
        uint8_t color = node_color(type);
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        if (same(type, "heredoc_body") && end > start && end <= length && line[end - 1] == '\n') --end;
        if (extra) {
            if (same(type, "expansion") || same(type, "simple_expansion")) color = HL_EXPANSION;
            if (same(type, "file_descriptor")) color = HL_REDIRECTION;
            if (count == 0) delimiters(extra, node);
            if (color == HL_COMMAND) token(extra, node, HL_COMMAND_NAME);
        }
        if (color && start <= end && end <= length) memset(colors + start, color, end - start);
    }
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        const char *child_type = ts_node_type(child);
        bool named = ts_node_is_named(child);
        if (error && !strcmp(child_type, "word") && command_position(node, i)) {
            range(child, HL_COMMAND, colors, length);
            if (extra) token(extra, child, HL_COMMAND_NAME);
        }
        // `[[`, `]]` are reserved words; `[` and `]` belong to the test builtin.
        if (test && !named)
            range(child, same(child_type, "[[") || same(child_type, "]]") ? HL_KEYWORD : HL_COMMAND, colors, length);
        if (extra) {
            const char *field = (command || redirect || function) ? ts_node_field_name_for_child(node, i) : NULL;
            if (command && field && same(field, "name")) {
                uint32_t at = ts_node_start_byte(child), end = ts_node_end_byte(child);
                if (at < end && end <= length) enter_command(&state, line + at, end - at, extra, 0);
            }
            if (command && field && same(field, "argument") &&
                decorate_argument(child, line, colors, length, extra, &state)) continue;
            if (redirect && !named && !same(child_type, "file_descriptor")) {
                operator = child_type;
                target = redirect_kind(operator);
            }
            if (redirect && field && same(field, "destination")) {
                if (target == REDIRECT_DUPLICATE && (same(child_type, "number") || word_equals(child, line, "-")))
                    range(child, HL_REDIRECTION, colors, length);
                else if (is_path(child))
                    token(extra, child, target == REDIRECT_INPUT || same(operator, "<&") ? HL_PATH_NAME : HL_OUTPUT_NAME);
            }
            if (function && field && same(field, "name")) range(child, HL_FUNCTION, colors, length);
            if (operand && same(child_type, "test_operator")) range(child, HL_OPTION, colors, length);
            if (operand && same(child_type, "word")) argument_token(extra, child);
            if ((redirect || same(type, "heredoc_redirect") || same(type, "herestring_redirect")) && !named)
                range(child, HL_REDIRECTION, colors, length);
            if (error && (same(child_type, "<<") || same(child_type, "<<-") || same(child_type, "<<<")))
                range(child, HL_REDIRECTION, colors, length);
            if ((same(type, "command_substitution") || same(type, "process_substitution") ||
                 same(type, "arithmetic_expansion")) && !named)
                range(child, HL_SUBSTITUTION, colors, length);
            if (same(type, "compound_statement") && (same(child_type, "((") || same(child_type, "))")))
                range(child, HL_KEYWORD, colors, length);
        }
        paint(child, line, colors, length, depth + 1, extra);
    }
}

static int parse(const char *line, size_t length)
{
    if (length > BINIT_HIGHLIGHT_LIMIT) return 0;
    if (!parser) {
        parser = ts_parser_new();
        if (!parser || !ts_parser_set_language(parser, tree_sitter_bash())) {binit_highlight_clear(); return 0;}
    }
    uint32_t size = (uint32_t)length, start = 0, suffix = 0;
    if (previous) {
        while (start < previous_length && start < size && previous_line[start] == line[start]) ++start;
        if (start == previous_length && start == size) return 1;
        while (suffix < previous_length - start && suffix < size - start && previous_line[previous_length-suffix-1] == line[size-suffix-1]) ++suffix;
        TSInputEdit edit = {start, previous_length-suffix, size-suffix, point_at(previous_line, start),
                            point_at(previous_line, previous_length-suffix), point_at(line, size-suffix)};
        ts_tree_edit(previous, &edit);
    }
    TSTree *tree = ts_parser_parse_string(parser, previous, line, size);
    if (!tree) {binit_highlight_clear(); return 0;}
    char *copy = malloc(length + 1);
    if (!copy) {ts_tree_delete(tree); binit_highlight_clear(); return 0;}
    memcpy(copy, line, length);
    copy[length] = '\0';
    if (previous) ts_tree_delete(previous);
    free(previous_line);
    previous = tree;
    previous_line = copy;
    previous_length = size;
    return 1;
}

int binit_highlight(const char *line, size_t length, uint8_t *colors)
{
    if (!parse(line, length)) return 0;
    memset(colors, 0, length);
    paint(ts_tree_root_node(previous), line, colors, (uint32_t)length, 0, NULL);
    return 1;
}

static bool is_stray_closer(const char *type)
{
    return same(type, ")") || same(type, "}") || same(type, "]") || same(type, "]]") ||
           same(type, "))") || same(type, "fi") || same(type, "done") || same(type, "esac") ||
           same(type, ";;") || same(type, ";&") || same(type, ";;&");
}

static bool is_binary_op(const char *type)
{
    return same(type, "|") || same(type, "||") || same(type, "|&") ||
           same(type, "&&") || same(type, ";") || same(type, "&");
}

static bool is_redirect_op(const char *type)
{
    return same(type, "<") || same(type, ">") || same(type, ">>") || same(type, "&>") ||
           same(type, "&>>") || same(type, "<>") || same(type, ">|") || same(type, "<<<") ||
           same(type, "<<") || same(type, "<<-") || same(type, "<&") || same(type, ">&");
}

static bool slice_is_redirect_op(const char *s, size_t n)
{
    return (n == 1 && (s[0] == '<' || s[0] == '>')) ||
           (n == 2 && (!memcmp(s, ">>", 2) || !memcmp(s, "&>", 2) || !memcmp(s, "<>", 2) ||
                       !memcmp(s, ">|", 2) || !memcmp(s, "<<", 2) || !memcmp(s, "<&", 2) ||
                       !memcmp(s, ">&", 2))) ||
           (n == 3 && (!memcmp(s, "&>>", 3) || !memcmp(s, "<<<", 3) || !memcmp(s, "<<-", 3)));
}

static bool slice_is_stray_closer(const char *s, size_t n)
{
    return (n == 1 && (s[0] == ')' || s[0] == '}' || s[0] == ']')) ||
           (n == 2 && (!memcmp(s, "]]", 2) || !memcmp(s, "))", 2) || !memcmp(s, "fi", 2) ||
                       !memcmp(s, ";;", 2) || !memcmp(s, ";&", 2))) ||
           (n == 3 && !memcmp(s, ";;&", 3)) ||
           (n == 4 && (!memcmp(s, "done", 4) || !memcmp(s, "esac", 4)));
}

static bool slice_is_binary_op(const char *s, size_t n)
{
    return (n == 1 && (s[0] == '|' || s[0] == ';' || s[0] == '&')) ||
           (n == 2 && (!memcmp(s, "||", 2) || !memcmp(s, "|&", 2) || !memcmp(s, "&&", 2)));
}

static bool prev_non_ws_is_op(const char *line, size_t pos)
{
    while (pos > 0 && (line[pos - 1] == ' ' || line[pos - 1] == '\t')) --pos;
    if (pos == 0) return true;
    char c = line[pos - 1];
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>' || c == '(' || c == '{' || c == '\n';
}

static bool error_is_unterminated_quote(TSNode error, const char *line, size_t length, size_t trimmed_end)
{
    uint32_t start = ts_node_start_byte(error), end = ts_node_end_byte(error);
    if (end < trimmed_end) return false;
    uint32_t count = ts_node_child_count(error);
    if (!count && start < end && end <= length && (line[start] == '\'' || line[start] == '"')) return true;
    for (uint32_t i = 0; i < count; ++i) {
        const char *type = ts_node_type(ts_node_child(error, i));
        if (!same(type, "\"") && !same(type, "'")) continue;
        uint32_t j = i + 1;
        while (j < count && !same(ts_node_type(ts_node_child(error, j)), type)) ++j;
        if (j == count) return true;
        i = j;
    }
    return false;
}

static size_t binary_op_at(const char *line, size_t pos, size_t length)
{
    if (pos >= length) return 0;
    if (pos + 1 < length &&
        ((line[pos] == '|' && (line[pos + 1] == '|' || line[pos + 1] == '&')) ||
         (line[pos] == '&' && line[pos + 1] == '&')))
        return 2;
    if (line[pos] == '|' || line[pos] == ';' || line[pos] == '&') return 1;
    return 0;
}

static bool is_stray_keyword_command(const char *s, size_t n)
{
    return (n == 2 && (!memcmp(s, "fi", 2) || !memcmp(s, "do", 2))) ||
           (n == 4 && (!memcmp(s, "done", 4) || !memcmp(s, "esac", 4) ||
                       !memcmp(s, "then", 4) || !memcmp(s, "elif", 4) || !memcmp(s, "else", 4)));
}

static void mark_errors(TSNode node, const char *line, size_t length, size_t trimmed_end,
                        uint8_t *colors, unsigned int depth)
{
    if (depth > 128) return;
    if (ts_node_is_error(node)) {
        if (error_is_unterminated_quote(node, line, length, trimmed_end)) return;
        uint32_t start = ts_node_start_byte(node), end = ts_node_end_byte(node);
        uint32_t count = ts_node_child_count(node);
        if (count == 0) {
            if (start < end && end <= length) {
                size_t span = (size_t)(end - start);
                if (slice_is_stray_closer(line + start, span) ||
                    (slice_is_binary_op(line + start, span) && prev_non_ws_is_op(line, start))) {
                    memset(colors + start, HL_SYNTAX_ERROR, span);
                } else if (slice_is_binary_op(line + start, span) || slice_is_redirect_op(line + start, span)) {
                    size_t next = end;
                    while (next < length && (line[next] == ' ' || line[next] == '\t')) ++next;
                    size_t nlen = binary_op_at(line, next, length);
                    if (nlen) memset(colors + next, HL_SYNTAX_ERROR, nlen);
                }
            }
            return;
        }
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_child(node, i);
            const char *ctype = ts_node_type(child);
            uint32_t cs = ts_node_start_byte(child), ce = ts_node_end_byte(child);
            if (cs < ce && ce <= length) {
                if (is_stray_closer(ctype)) {
                    memset(colors + cs, HL_SYNTAX_ERROR, (size_t)(ce - cs));
                    continue;
                }
                if (is_binary_op(ctype) || is_redirect_op(ctype)) {
                    if (is_binary_op(ctype) && prev_non_ws_is_op(line, cs)) {
                        memset(colors + cs, HL_SYNTAX_ERROR, (size_t)(ce - cs));
                    } else {
                        size_t next = ce;
                        while (next < length && (line[next] == ' ' || line[next] == '\t')) ++next;
                        size_t nlen = binary_op_at(line, next, length);
                        if (nlen) memset(colors + next, HL_SYNTAX_ERROR, nlen);
                    }
                    continue;
                }
            }
            mark_errors(child, line, length, trimmed_end, colors, depth + 1);
        }
        return;
    }
    if (ts_node_is_missing(node)) {
        uint32_t pos = ts_node_start_byte(node);
        while (pos < length && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        size_t nlen = binary_op_at(line, pos, length);
        if (nlen) memset(colors + pos, HL_SYNTAX_ERROR, nlen);
        return;
    }
    if (same(ts_node_type(node), "command_name") && ts_node_child_count(node) == 1) {
        TSNode child = ts_node_child(node, 0);
        uint32_t cs = ts_node_start_byte(child), ce = ts_node_end_byte(child);
        if (same(ts_node_type(child), "word") && cs < ce && ce <= length &&
            is_stray_keyword_command(line + cs, (size_t)(ce - cs))) {
            memset(colors + cs, HL_SYNTAX_ERROR, (size_t)(ce - cs));
        }
        return;
    }
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        mark_errors(ts_node_child(node, i), line, length, trimmed_end, colors, depth + 1);
    }
}

/* Walk the Tree-Sitter AST to flag genuine syntax errors (stray closers, stray keywords in
   command position, doubled operators, broken redirections) even on lines containing quotes or
   expansions, while leaving safe incomplete-at-end-of-line constructs unmarked while typing. */
void binit_highlight_errors(const char *line, size_t length, uint8_t *colors)
{
    if (!previous || previous_length != length || memcmp(previous_line, line, length) != 0) return;
    TSNode root = ts_tree_root_node(previous);
    size_t trimmed_end = length;
    while (trimmed_end > 0 && (line[trimmed_end - 1] == ' ' || line[trimmed_end - 1] == '\t')) --trimmed_end;
    mark_errors(root, line, length, trimmed_end, colors, 0);
}

int binit_highlight_extended(const char *line, size_t length, size_t cursor, uint8_t *colors,
                             struct binit_highlight_tokens *tokens, binit_highlight_alias_fn alias,
                             const char *extra_subcommands)
{
    tokens->count = 0;
    if (!parse(line, length)) return 0;
    struct decoration extra = {.tokens = tokens, .alias = alias, .extra_subcommands = extra_subcommands,
                               .cursor = cursor, .depth = 0, .overflow = 0, .opening = {0}, .closing = {0}};
    memset(colors, 0, length);
    paint(ts_tree_root_node(previous), line, colors, (uint32_t)length, 0, &extra);
    memset(colors + extra.opening.start, HL_BRACKET, extra.opening.width);
    memset(colors + extra.closing.start, HL_BRACKET, extra.closing.width);
    return 1;
}

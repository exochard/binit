#ifndef BINIT_SHELL_PARSE_H
#define BINIT_SHELL_PARSE_H

#include <stdbool.h>
#include <stddef.h>

typedef const char *(*binit_alias_lookup_fn)(const char *word, size_t length);

/* Commands that execute the command named by a later word. `values` lists short options whose
   argument is the next word; `positionals` counts operands before the wrapped command (such as
   timeout's duration); `assignments` is true when NAME=value pairs may precede the command. */
struct binit_precommand {
    const char *name;
    const char *values;
    unsigned char positionals;
    bool assignments;
};

#define BINIT_MAX_COMMAND_WORDS 64

struct binit_command_context {
    bool in_quote;            /* point is inside an unclosed quote */
    char quote_char;          /* '\'' or '"' when in_quote */
    bool in_arithmetic;       /* point is inside (( ... )) or $(( ... )) */
    bool after_redirect;      /* current word is a redirection target */
    bool command_position;    /* word at/starting at point is in command position */
    size_t word_start;        /* byte start of word ending at point (== point if after space/sep) */
    size_t word_end;          /* == point */
    bool word_quoted;         /* current word contains quotes or backslash escapes */
    bool word_has_expansion;  /* current word contains unquoted $ or ` (or $/` in double quotes) */
    char command[96];         /* resolved effective command basename, or "" */
    char first_args[2][96];   /* first two non-option arguments after resolved command */
    size_t arg_count;         /* count of non-option arguments after resolved command */
    bool after_double_dash;   /* `--` appeared after the resolved command */
};

const struct binit_precommand *binit_find_precommand(const char *word, size_t length);
bool binit_lookup_precommand(const char *word, size_t length, const char *extra_list,
                             struct binit_precommand *out);

size_t binit_assignment_name(const char *word, size_t length);
bool binit_is_command_opener(const char *word, size_t length);

bool binit_unescape_literal(const char *start, const char *end, char *out, size_t capacity, bool *quoted);
bool binit_alias_reshapes_str(const char *name, const char *value, binit_alias_lookup_fn alias_fn);

bool binit_analyze_command(const char *line, size_t length, size_t point,
                           binit_alias_lookup_fn alias_fn, const char *extra_precommands,
                           struct binit_command_context *out);

size_t binit_split_words(const char *line, size_t length, char *buf, size_t buf_size,
                         const char **words, size_t max_words, bool *trailing_space);

#endif

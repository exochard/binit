#ifndef BINIT_HIGHLIGHT_H
#define BINIT_HIGHLIGHT_H
#include <stddef.h>
#include <stdint.h>

enum binit_highlight_color {
    HL_PLAIN, HL_COMMENT, HL_STRING, HL_COMMAND, HL_VARIABLE, HL_KEYWORD,
    HL_ALIAS, HL_FUNCTION, HL_BUILTIN, HL_EXTERNAL, HL_MISSING, HL_PATH,
    HL_MISSING_PATH, HL_OPTION, HL_EXPANSION, HL_SUBSTITUTION, HL_REDIRECTION,
    HL_BRACKET, HL_SUBCOMMAND, HL_SYNTAX_ERROR, HL_COLOR_COUNT
};

#define BINIT_HIGHLIGHT_LIMIT 4096u
#define BINIT_HIGHLIGHT_TOKENS 64u

/* What a looked-up word is: a command, a file the command reads (missing is an error), an argument
   (underlined only when it exists), the argument under the cursor (also underlined while it is the
   start of an existing name), a file the command writes (missing is fine while its directory exists),
   a potential dynamic subcommand (Git alias or <cmd>-<sub> on PATH), or a pattern (underlined when it
   matches something). */
enum binit_highlight_role {
    HL_COMMAND_NAME, HL_PATH_NAME, HL_ARGUMENT_NAME, HL_PARTIAL_NAME,
    HL_OUTPUT_NAME, HL_SUBCOMMAND_NAME, HL_PATTERN_NAME
};

struct binit_highlight_token {
    uint16_t start, end;
    enum binit_highlight_role role;
    char command[32];
};

struct binit_highlight_tokens {
    size_t count;
    struct binit_highlight_token items[BINIT_HIGHLIGHT_TOKENS];
};

int binit_highlight(const char *line, size_t length, uint8_t *colors);
/* The text an alias expands to, or NULL when the word is no alias. */
typedef const char *(*binit_highlight_alias_fn)(const char *word, size_t length);

int binit_highlight_extended(const char *line, size_t length, size_t cursor, uint8_t *colors,
                             struct binit_highlight_tokens *tokens, binit_highlight_alias_fn alias,
                             const char *extra_subcommands);
void binit_highlight_clear(void);
void binit_highlight_errors(const char *line, size_t length, uint8_t *colors);
#endif

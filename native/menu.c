#define _XOPEN_SOURCE 700
#include "menu.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool term_matches(const unsigned char *value, const unsigned char *term, size_t size, bool fuzzy)
{
    if (fuzzy) {
        size_t matched = 0;
        for (; *value; ++value)
            if (fold(*value) == fold(term[matched]) && ++matched == size) return true;
        return false;
    }
    for (; *value; ++value) {
        size_t i = 0;
        while (i < size && value[i] && fold(value[i]) == fold(term[i])) ++i;
        if (i == size) return true;
    }
    return false;
}

bool binit_query_matches(const char *value, const char *query, enum binit_match match)
{
    const unsigned char *term = (const unsigned char *)query;
    if (match == BINIT_LITERAL)
        return !*term || term_matches((const unsigned char *)value, term, strlen(query), false);
    while (*term) {
        while (*term == ' ' || *term == '\t') ++term;
        size_t size = strcspn((const char *)term, " \t");
        if (size && !term_matches((const unsigned char *)value, term, size, match == BINIT_FUZZY)) return false;
        term += size;
    }
    return true;
}

static bool mark_term(const unsigned char *text, size_t length, const unsigned char *term,
                      size_t size, bool fuzzy, unsigned char *mask)
{
    if (!size || !length) return false;
    if (fuzzy) {
        size_t matched = 0;
        for (size_t i = 0; i < length && matched < size; ++i) {
            if (fold(text[i]) == fold(term[matched])) ++matched;
        }
        if (matched != size) return false;
        matched = 0;
        for (size_t i = 0; i < length && matched < size; ++i) {
            if (fold(text[i]) == fold(term[matched])) {
                mask[i] = 1;
                ++matched;
            }
        }
        return true;
    }
    if (size > length) return false;
    for (size_t i = 0; i + size <= length; ++i) {
        size_t j = 0;
        while (j < size && fold(text[i + j]) == fold(term[j])) ++j;
        if (j == size) {
            for (j = 0; j < size; ++j) mask[i + j] = 1;
            return true;
        }
    }
    return false;
}

/* A highlight covers whole characters: a byte match inside a UTF-8 sequence marks the sequence, so
   no escape code lands between its bytes. */
static void widen_to_characters(const unsigned char *text, size_t length, unsigned char *mask)
{
    size_t i = 0;
    while (i < length) {
        size_t size = text[i] < 0xc0 ? 1 : text[i] < 0xe0 ? 2 : text[i] < 0xf0 ? 3 : 4;
        size_t end = i + 1;
        while (end < length && end < i + size && (text[end] & 0xc0) == 0x80) ++end;
        bool marked = false;
        for (size_t j = i; j < end; ++j) marked |= mask[j] != 0;
        if (marked) memset(mask + i, 1, end - i);
        i = end;
    }
}

bool binit_match_mask(const char *text, const char *query, enum binit_match match,
                      unsigned char *mask, size_t limit)
{
    if (!text || !mask || !limit) return false;
    size_t length = strnlen(text, limit);
    memset(mask, 0, length);
    if (!query || !*query) return false;
    const unsigned char *hay = (const unsigned char *)text;
    const unsigned char *term = (const unsigned char *)query;
    bool any = false;
    if (match == BINIT_LITERAL) {
        any = mark_term(hay, length, term, strlen(query), false, mask);
    } else {
        while (*term) {
            while (*term == ' ' || *term == '\t') ++term;
            size_t size = strcspn((const char *)term, " \t");
            if (size) any |= mark_term(hay, length, term, size, match == BINIT_FUZZY, mask);
            term += size;
        }
    }
    if (any) widen_to_characters(hay, length, mask);
    return any;
}

static bool literal_in(const char *text, const unsigned char *query, const size_t *prefix, size_t length)
{
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        unsigned char c = fold(*p);
        while (j > 0 && c != query[j]) j = prefix[j - 1];
        if (c == query[j]) ++j;
        if (j == length) return true;
    }
    return false;
}

static void filter(struct binit_menu *menu)
{
    unsigned char query[BINIT_QUERY_SIZE];
    size_t prefix[BINIT_QUERY_SIZE] = {0};
    size_t length = strlen(menu->query);
    size_t previous = binit_menu_choice(menu);
    for (size_t i = 0; i < length; ++i) query[i] = fold((unsigned char)menu->query[i]);
    for (size_t i = 1, j = 0; i < length; ++i) {
        while (j > 0 && query[i] != query[j]) j = prefix[j - 1];
        if (query[i] == query[j]) ++j;
        prefix[i] = j;
    }
    menu->count = menu->selected = 0;
    for (size_t i = 0; i < menu->total; ++i) {
        bool literal = menu->match == BINIT_LITERAL;
        const char *note = menu->notes ? menu->notes[i] : NULL;
        bool matched = literal ? length == 0 || literal_in(menu->values[i], query, prefix, length)
                               : binit_query_matches(menu->values[i], menu->query, menu->match);
        if (!matched && note)
            matched = literal ? literal_in(note, query, prefix, length) : binit_query_matches(note, menu->query, menu->match);
        if (matched) {
            if (i + 1 == previous) menu->selected = menu->count;
            menu->visible[menu->count++] = i;
        }
    }
}

int binit_menu_init(struct binit_menu *menu, const char *const *values, size_t count)
{
    if (menu == NULL) return -1;
    memset(menu, 0, sizeof *menu);
    if (count > BINIT_MENU_LIMIT || (count != 0 && values == NULL)) return -1;
    size_t remaining = (size_t)8 * 1024 * 1024;
    for (size_t i = 0; i < count; ++i) {
        if (values[i] == NULL || remaining == 0) return -1;
        size_t length = strnlen(values[i], remaining);
        if (length >= remaining) return -1;
        remaining -= length + 1;
    }
    menu->visible = count ? malloc(count * sizeof *menu->visible) : NULL;
    if (count && menu->visible == NULL) return -1;
    menu->values = values;
    menu->total = count;
    filter(menu);
    return 0;
}

void binit_menu_free(struct binit_menu *menu)
{
    if (menu == NULL) return;
    free(menu->visible);
    memset(menu, 0, sizeof *menu);
}

bool binit_menu_append(struct binit_menu *menu, unsigned char byte)
{
    size_t length = strlen(menu->query);
    if (byte < 32 || byte == 127 || length + 1 >= sizeof menu->query) return false;
    menu->query[length] = (char)byte;
    menu->query[length + 1] = '\0';
    filter(menu);
    return true;
}

void binit_menu_backspace(struct binit_menu *menu)
{
    size_t length = strlen(menu->query);
    if (length == 0) return;
    --length;
    while (length > 0 && ((unsigned char)menu->query[length] & 0xc0u) == 0x80u) --length;
    menu->query[length] = '\0';
    filter(menu);
}

/* Applies the query again after values or notes changed; the selected value stays selected while it matches. */
void binit_menu_refilter(struct binit_menu *menu)
{
    filter(menu);
}

void binit_menu_clear(struct binit_menu *menu)
{
    menu->query[0] = '\0';
    filter(menu);
}

void binit_menu_move(struct binit_menu *menu, ptrdiff_t distance)
{
    if (menu->count == 0) return;
    ptrdiff_t count = (ptrdiff_t)menu->count;
    ptrdiff_t position = (ptrdiff_t)menu->selected + distance % count;
    menu->selected = (size_t)((position + count) % count);
}

void binit_menu_grid_move(struct binit_menu *menu, int horizontal, int vertical, size_t columns)
{
    if (menu->count == 0 || columns == 0) return;
    if (columns > menu->count) columns = menu->count;
    size_t rows = (menu->count + columns - 1) / columns;
    size_t row = menu->selected / columns;
    size_t column = menu->selected % columns;
    if (vertical) {
        row = vertical > 0 ? (row + 1) % rows : (row + rows - 1) % rows;
    }
    size_t length = menu->count - row * columns;
    if (length > columns) length = columns;
    if (column >= length) column = length - 1;
    if (horizontal) column = horizontal > 0 ? (column + 1) % length : (column + length - 1) % length;
    menu->selected = row * columns + column;
}

size_t binit_menu_choice(const struct binit_menu *menu)
{
    return menu->count ? menu->visible[menu->selected] + 1 : 0;
}

static bool hidden(wchar_t c)
{
    return (c >= 0x80 && c <= 0x9f) || c == 0x061c || c == 0x200e || c == 0x200f ||
           (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069);
}

int binit_text(char *output, size_t capacity, const char *input, int maximum)
{
    if (output == NULL || capacity == 0) return 0;
    output[0] = '\0';
    if (input == NULL || maximum <= 0) return 0;
    size_t used = 0, last = 0;
    int columns = 0, before_last = 0;
    mbstate_t state = {0};
    while (*input) {
        wchar_t code;
        // Bash calls this on its main thread; decoding uses a private state.
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        size_t bytes = mbrtowc(&code, input, MB_LEN_MAX, &state);
        char escaped[16];
        const char *text = input;
        size_t length = bytes;
        int width;
        if (bytes == (size_t)-1 || bytes == (size_t)-2) {
            memset(&state, 0, sizeof state);
            bytes = 1;
            snprintf(escaped, sizeof escaped, "\\x%02x", (unsigned int)(unsigned char)*input);
            text = escaped;
            length = 4;
            width = 4;
        } else {
            width = wcwidth(code);
            if (code < 32 || code == 127 || hidden(code) || width < 0 || (width == 0 && columns == 0)) {
                if (code == '\n' || code == '\r' || code == '\t' || code == 27) {
                    escaped[0] = '\\';
                    escaped[1] = (char)(code == '\n' ? 'n' : code == '\r' ? 'r' : code == '\t' ? 't' : 'e');
                    escaped[2] = '\0';
                } else {
                    snprintf(escaped, sizeof escaped, code <= 0xffff ? "\\u%04x" : "\\U%08x", (unsigned int)code);
                }
                text = escaped;
                length = strlen(escaped);
                width = (int)length;
            }
        }
        if (width > maximum - columns || length >= capacity - used) break;
        if (width > 0) {last = used; before_last = columns;}
        memcpy(output + used, text, length);
        used += length;
        columns += width;
        input += bytes;
    }
    if (*input) {
        if (columns >= maximum) {used = last; columns = before_last;}
        if (capacity - used >= 4 && columns < maximum) {
            memcpy(output + used, "\xe2\x80\xa6", 3);
            used += 3;
            ++columns;
        }
    }
    output[used] = '\0';
    return columns;
}

size_t binit_relative_time(char *output, size_t capacity, time_t now, time_t when)
{
    if (!output || capacity == 0) return 0;
    output[0] = '\0';
    if (when <= 0 || now <= 0) return 0;
    /* A time ahead of the clock (skew, a copied history file) has no honest relative form. */
    if (when > now + 60) return 0;
    long long diff = now > when ? (long long)(now - when) : 0;
    int written;
    if (diff < 60) {
        written = snprintf(output, capacity, "<1m ago");
    } else if (diff < 3600) {
        written = snprintf(output, capacity, "%lldm ago", diff / 60);
    } else if (diff < 86400) {
        written = snprintf(output, capacity, "%lldh ago", diff / 3600);
    } else if (diff < 14 * 86400) {
        written = snprintf(output, capacity, "%lldd ago", diff / 86400);
    } else if (diff < 60 * 86400) {
        written = snprintf(output, capacity, "%lldw ago", diff / (7 * 86400));
    } else if (diff < 365 * 86400) {
        written = snprintf(output, capacity, "%lldmo ago", diff / (30 * 86400));
    } else {
        written = snprintf(output, capacity, "%lldy ago", diff / (365 * 86400));
    }
    if (written < 0) {
        output[0] = '\0';
        return 0;
    }
    return (size_t)written >= capacity ? capacity - 1 : (size_t)written;
}

size_t binit_duration_ms(char *output, size_t capacity, long ms)
{
    if (!output || capacity == 0) return 0;
    output[0] = '\0';
    if (ms < 1000) return 0;
    int written;
    if (ms < 60000) {
        written = snprintf(output, capacity, "%.1fs", (double)ms / 1000.0);
    } else if (ms < 3600000) {
        long seconds = ms / 1000;
        written = snprintf(output, capacity, "%ldm %lds", seconds / 60, seconds % 60);
    } else {
        long minutes = ms / 60000;
        written = snprintf(output, capacity, "%ldh %ldm", minutes / 60, minutes % 60);
    }
    if (written < 0) {
        output[0] = '\0';
        return 0;
    }
    return (size_t)written >= capacity ? capacity - 1 : (size_t)written;
}

int binit_short_path(char *output, size_t capacity, const char *path, const char *home, int maximum)
{
    if (!output || capacity == 0) return 0;
    output[0] = '\0';
    if (!path || !*path || maximum <= 0) return 0;
    char source[4097];
    const char *display = path;
    if (home && *home && strcmp(home, "/") != 0) {
        size_t home_len = strlen(home);
        while (home_len > 1 && home[home_len - 1] == '/') --home_len;
        if (strncmp(path, home, home_len) == 0 && (path[home_len] == '\0' || path[home_len] == '/')) {
            int written = snprintf(source, sizeof source, "~%s", path + home_len);
            if (written > 0 && (size_t)written < sizeof source) display = source;
        }
    }
    char full[4097];
    int full_width = binit_text(full, sizeof full, display, 4096);
    if (full_width <= maximum) {
        return binit_text(output, capacity, display, maximum);
    }
    // Keep the trailing path components when the path is wider than the available room.
    const char *slash = display;
    const char *best = NULL;
    while ((slash = strchr(slash, '/')) != NULL) {
        char candidate[4097];
        int n = snprintf(candidate, sizeof candidate, "\xe2\x80\xa6%s", slash);
        if (n > 0 && (size_t)n < sizeof candidate) {
            char probe[4097];
            if (binit_text(probe, sizeof probe, candidate, maximum) <= maximum &&
                strcmp(probe, candidate) == 0) {
                best = slash;
                break;
            }
        }
        ++slash;
    }
    if (best) {
        char candidate[4097];
        snprintf(candidate, sizeof candidate, "\xe2\x80\xa6%s", best);
        return binit_text(output, capacity, candidate, maximum);
    }
    return binit_text(output, capacity, display, maximum);
}

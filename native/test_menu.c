#define _XOPEN_SOURCE 700
#include "menu.h"
#include <assert.h>
#include <limits.h>
#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void append(struct binit_menu *menu, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        assert(binit_menu_append(menu, *p));
    }
}

int main(void)
{
    // The test sets its locale before running any code; it creates no threads.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    assert(setlocale(LC_CTYPE, "C.UTF-8") != NULL);
    const char *values[] = {"alpha one", "ALPHA two", "caffè", "other", "fifth", "sixth", "last"};
    struct binit_menu menu;
    assert(binit_menu_init(&menu, values, 7) == 0);
    assert(binit_menu_choice(&menu) == 1);
    binit_menu_grid_move(&menu, 1, 0, 3);
    assert(binit_menu_choice(&menu) == 2);
    binit_menu_grid_move(&menu, 0, 1, 3);
    assert(binit_menu_choice(&menu) == 5);
    binit_menu_grid_move(&menu, 0, 1, 3);
    assert(binit_menu_choice(&menu) == 7);
    binit_menu_grid_move(&menu, 0, -1, 3);
    assert(binit_menu_choice(&menu) == 4);
    binit_menu_grid_move(&menu, 0, 1, SIZE_MAX);
    assert(menu.selected < menu.count);
    binit_menu_move(&menu, PTRDIFF_MIN);
    assert(menu.selected < menu.count);
    append(&menu, "alpha");
    assert(menu.count == 2);
    binit_menu_move(&menu, 1);
    size_t choice = binit_menu_choice(&menu);
    binit_menu_backspace(&menu);
    assert(binit_menu_choice(&menu) == choice);
    binit_menu_clear(&menu);
    append(&menu, "caffè");
    assert(menu.count == 1 && binit_menu_choice(&menu) == 3);
    binit_menu_backspace(&menu);
    assert(strcmp(menu.query, "caff") == 0);
    binit_menu_clear(&menu);
    append(&menu, "does not exist");
    assert(menu.count == 0 && binit_menu_choice(&menu) == 0);
    binit_menu_move(&menu, 7);
    assert(!binit_menu_append(&menu, 27));
    binit_menu_clear(&menu);
    for (size_t i = 0; i < BINIT_QUERY_SIZE - 1; ++i) assert(binit_menu_append(&menu, 'a'));
    assert(!binit_menu_append(&menu, 'a'));
    binit_menu_free(&menu);
    assert(binit_menu_init(&menu, NULL, 0) == 0);
    binit_menu_grid_move(&menu, 0, 1, 3);
    assert(binit_menu_choice(&menu) == 0);
    binit_menu_free(&menu);
    assert(binit_menu_init(&menu, values, BINIT_MENU_LIMIT + 1) == -1);
    const char *invalid[] = {NULL};
    assert(binit_menu_init(&menu, invalid, 1) == -1);
    const char *options[] = {"--alpha", "--beta", "--gamma"};
    const char *notes[] = {"the first letter", "the SECOND letter", NULL};
    assert(binit_menu_init(&menu, options, 3) == 0);
    menu.notes = notes;
    for (const char *p = "second"; *p; ++p) assert(binit_menu_append(&menu, (unsigned char)*p));
    assert(menu.count == 1 && binit_menu_choice(&menu) == 2);
    binit_menu_clear(&menu);
    for (const char *p = "gam"; *p; ++p) assert(binit_menu_append(&menu, (unsigned char)*p));
    assert(menu.count == 1 && binit_menu_choice(&menu) == 3);
    binit_menu_free(&menu);

    /* Notes that arrive while the menu is open: the query applies to them and the chosen value stays chosen. */
    const char *late_notes[] = {"a gate opens", "the second letter", NULL};
    assert(binit_menu_init(&menu, options, 3) == 0);
    append(&menu, "second");
    assert(menu.count == 0 && binit_menu_choice(&menu) == 0);
    menu.notes = late_notes;
    binit_menu_refilter(&menu);
    assert(menu.count == 1 && binit_menu_choice(&menu) == 2);
    menu.notes = NULL;
    binit_menu_clear(&menu);
    append(&menu, "ga");
    assert(menu.count == 1 && menu.selected == 0 && binit_menu_choice(&menu) == 3);
    menu.notes = late_notes;
    binit_menu_refilter(&menu);
    assert(menu.count == 2 && menu.selected == 1 && binit_menu_choice(&menu) == 3);
    binit_menu_clear(&menu);
    binit_menu_move(&menu, -1);
    assert(binit_menu_choice(&menu) == 2);
    menu.notes = NULL;
    binit_menu_refilter(&menu);
    assert(menu.count == 3 && binit_menu_choice(&menu) == 2);
    append(&menu, "alpha");
    menu.notes = late_notes;
    binit_menu_refilter(&menu);
    assert(menu.count == 1 && menu.selected < menu.count && binit_menu_choice(&menu) == 1);
    binit_menu_free(&menu);

    char output[128];
    assert(binit_text(output, sizeof output, "normal", 30) == 6);
    assert(strcmp(output, "normal") == 0);
    binit_text(output, sizeof output, "\033[31mevil\n\t\001", 100);
    assert(strcmp(output, "\\e[31mevil\\n\\t\\u0001") == 0);
    binit_text(output, sizeof output, "\xc2\x9b\xe2\x80\xae", 100);
    assert(strcmp(output, "\\u009b\\u202e") == 0);
    binit_text(output, sizeof output, "\xd8\x9c\xe2\x80\x8e\xe2\x80\x8f", 100);
    assert(strcmp(output, "\\u061c\\u200e\\u200f") == 0);
    binit_text(output, sizeof output, "\xff", 100);
    assert(strcmp(output, "\\xff") == 0);
    assert(binit_text(output, sizeof output, "界a", 3) == 3);
    assert(strcmp(output, "界a") == 0);
    assert(binit_text(output, sizeof output, "界a", 2) <= 2);
    assert(strcmp(output, "…") == 0);
    assert(binit_text(output, sizeof output, "e\xcc\x81", 1) == 1);
    assert(strcmp(output, "e\xcc\x81") == 0);
    for (size_t capacity = 1; capacity < 10; ++capacity) {
        memset(output, 0x7f, sizeof output);
        assert(binit_text(output, capacity, "\033[31m界abcdef", 5) <= 5);
        assert(memchr(output, '\0', capacity) != NULL);
        assert((unsigned char)output[capacity] == 0x7f);
    }

    unsigned char mask[64];
    assert(!binit_match_mask("binit status", "", BINIT_LITERAL, mask, sizeof mask));
    assert(binit_match_mask("binit status", "STAT", BINIT_LITERAL, mask, sizeof mask));
    assert(mask[0] == 0 && mask[6] == 1 && mask[9] == 1 && mask[10] == 0);
    assert(binit_match_mask("git commit -m fix", "fix git", BINIT_WORDS, mask, sizeof mask));
    assert(mask[0] == 1 && mask[2] == 1 && mask[4] == 0 && mask[14] == 1 && mask[16] == 1);
    assert(binit_match_mask("binit profile", "bpr", BINIT_FUZZY, mask, sizeof mask));
    assert(mask[0] == 1 && mask[6] == 1 && mask[7] == 1 && mask[1] == 0);

    char rel[32];
    time_t now = 1795943708;
    assert(binit_relative_time(rel, sizeof rel, now, 0) == 0 && rel[0] == '\0');
    assert(binit_relative_time(rel, sizeof rel, now, now - 15) > 0 && strcmp(rel, "<1m ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 125) > 0 && strcmp(rel, "2m ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 7200) > 0 && strcmp(rel, "2h ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 3 * 86400) > 0 && strcmp(rel, "3d ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 21 * 86400) > 0 && strcmp(rel, "3w ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 95 * 86400) > 0 && strcmp(rel, "3mo ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now - 400 * 86400) > 0 && strcmp(rel, "1y ago") == 0);

    char dur[32];
    assert(binit_duration_ms(dur, sizeof dur, 0) == 0 && dur[0] == '\0');
    assert(binit_duration_ms(dur, sizeof dur, 999) == 0 && dur[0] == '\0');
    assert(binit_duration_ms(dur, sizeof dur, 1800) > 0 && strcmp(dur, "1.8s") == 0);
    assert(binit_duration_ms(dur, sizeof dur, 135000) > 0 && strcmp(dur, "2m 15s") == 0);
    assert(binit_duration_ms(dur, sizeof dur, 3660000) > 0 && strcmp(dur, "1h 1m") == 0);

    char shortp[128];
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice", "/users/alice", 30) == 1);
    assert(strcmp(shortp, "~") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/Projects/binit", "/users/alice", 40) > 0);
    assert(strcmp(shortp, "~/Projects/binit") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice2/work", "/users/alice", 40) > 0);
    assert(strcmp(shortp, "/users/alice2/work") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/Projects/deep/binit/native", "/users/alice", 16) <= 16);
    assert(strcmp(shortp, "…/binit/native") == 0);

    /* "é" fuzzy-matches the bytes of "ñ©"; the marks cover both whole characters. */
    unsigned char wide[16];
    assert(binit_match_mask("\xc3\xb1\xc2\xa9", "\xc3\xa9", BINIT_FUZZY, wide, sizeof wide));
    assert(wide[0] == 1 && wide[1] == 1 && wide[2] == 1 && wide[3] == 1);
    assert(binit_match_mask("caf\xc3\xa9 x", "\xc3\xa9", BINIT_LITERAL, wide, sizeof wide));
    assert(wide[2] == 0 && wide[3] == 1 && wide[4] == 1 && wide[5] == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now + 30) > 0 && strcmp(rel, "<1m ago") == 0);
    assert(binit_relative_time(rel, sizeof rel, now, now + 3600) == 0 && rel[0] == '\0');
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/src", "/users/alice/", 40) > 0);
    assert(strcmp(shortp, "~/src") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/src", "", 40) > 0);
    assert(strcmp(shortp, "/users/alice/src") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/src", "/", 40) > 0);
    assert(strcmp(shortp, "/users/alice/src") == 0);
    assert(binit_short_path(shortp, sizeof shortp, "/users/alice/src", NULL, 40) > 0);
    assert(strcmp(shortp, "/users/alice/src") == 0);

    puts("menu model and terminal text: PASS");
    return 0;
}

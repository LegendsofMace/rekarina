// The achievements of OoT (oot_achievements.c): the steps of the game's own stat counters and the foes defeated at
// least once, read live from the game data; what is unlocked is kept in the profile folder, never in the game's save.
#ifndef OOT_ACHIEVEMENTS_H
#define OOT_ACHIEVEMENTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { ACH_STEPS = 4 };   // bronze, silver, gold, master

// One stat with its steps, as the menu shows it.
typedef struct {
    const char *what;            // the stat in plain English words, for the log ("enemies defeated")
    const char *icon;            // the game's item icon for it (UI/Tex/Icon/<icon>.bntx.zs); NULL: none
    int name, desc;              // UiTextId of its name and description
    int unit;                    // ACH_UNIT_*: how the value is shown
    int steps;                   // how many steps it has (a step whose threshold is not known yet is left out)
    int64_t threshold[ACH_STEPS];
    int64_t value;               // the counter now; -1 not read yet
    unsigned got;                // bit k: step k unlocked
    int64_t got_at[ACH_STEPS];   // when (seconds since 1970, UTC), 0 not yet
} AchStat;
enum { ACH_UNIT_COUNT, ACH_UNIT_SECONDS, ACH_UNIT_METRES };

// One foe of the hall: its name and caption in the game's own words (its message file, the game's language), how many
// times it was defeated, when it was first seen defeated (0: never: the menu shows "???").
typedef struct {
    char name[96];
    char caption[512];
    int32_t count;
    int64_t got_at;
} AchFoe;

// An unlock for the toast, oldest first.
typedef struct {
    int kind;        // ACH_EVENT_*
    int index;       // the stat or the foe
    int step;        // the step reached (stats, the hall)
    int64_t value;   // the counter when it was reached; for ACH_EVENT_LOADED, how many came with the save
} AchEvent;
// ACH_EVENT_LOADED: a save just loaded brought value unlocks at once (one toast for all of them)
enum { ACH_EVENT_STEP, ACH_EVENT_FOE, ACH_EVENT_HALL, ACH_EVENT_LOADED };

void ach_init(void);                    // main.c: the poller thread; it idles while the setting is off
int ach_on(void);                       // REKARINA_ACHIEVEMENTS
int ach_stat_count(void);
int ach_stat(int i, AchStat *out);      // 1 when i is a stat
int ach_foe_count(void);                // the foes found in the game data (0 before the first look)
int ach_foe(int i, AchFoe *out);
int ach_hall_steps(int64_t threshold[ACH_STEPS], unsigned *got, int64_t got_at[ACH_STEPS]);   // the hall's own steps
void ach_totals(int *got, int *total);  // unlocked so far and all there are
int ach_event_pop(AchEvent *out);       // 1 and the oldest unlock not shown yet
int ach_event_count(void);              // unlocks waiting for their toast
enum { ACH_ICON_SUMMARY, ACH_ICON_HALL };
const char *ach_icon(int which);        // the item icon of the summary row or of the hall
// Every foe's name and caption in the game's language, one per line, for the menu's font atlas; NULL until the RomFS is
// up, and for a language whose letters the menu font's base ranges cover.
const char *ach_foe_words(void);
void ach_sound(const AchEvent *e);      // its toast's sound (the game's own), when the setting is on

// The probe (--probe-achievements): the hash, the save reader and the store on made-up data; no game files.
int probe_achievements(void);

#ifdef __cplusplus
}
#endif
#endif

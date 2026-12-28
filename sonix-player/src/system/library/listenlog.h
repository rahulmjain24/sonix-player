#ifndef LISTENLOG_H
#define LISTENLOG_H

#include <stdbool.h>

// ---------------------------------------------------------------------------
// The listening log: one row for every play that counted, with when it was and
// how much of it was heard. Nothing shows it yet; it is what statistics over a
// month or a year are to be worked out from, which PLAY_COUNTS (a total and
// the last time) and PLAY_HISTORY (the last thousand) cannot answer.
//
// It is playcount.c that decides what a play is and when it counts: the log
// takes exactly the plays library_note_play() counts for the Most played list,
// by the same path.
//
// In a file of its own, <card>/.local/listening.db, so that nothing done to
// the index -- a rescan, a damaged library.db put aside -- reaches it:
//
//   TRACKS  one row per path, with the tags it had when it was last played
//   PLAYS   one row per play, pointing at its track
//
// Nothing is ever trimmed, and a track deleted from the card keeps its rows.
// ---------------------------------------------------------------------------

typedef struct {
	unsigned generation; // which play this is: the same one keeps its row
	char path[512];		 // as PLAY_COUNTS has it
	char title[256];
	char artist[256];
	char album_artist[256];
	char album[256];
	char genre[128];
	int year;			 // 0 if unknown
	int duration;		 // seconds
	long long played_at; // UTC seconds at the start, 0 if the clock was not set
	int utc_offset;		 // seconds to add to played_at for the local time then
	int listened;		 // seconds actually played so far
} listenlog_play_t;

// Where the card is; the log goes in its .local folder. NULL or empty forgets
// it, once what was waiting has been written: nothing touches the card after
// that returns. Once at startup and on every card change.
void listenlog_set_root(const char *card_root);

// Writes `play` down, or brings the row it already has up to date. Returns at
// once: a thread of its own does the writing, so a slow card does not hold up
// the interface.
void listenlog_note(const listenlog_play_t *play);

// Writes what is waiting before returning. The power going off, the card going
// away.
void listenlog_flush(void);

#endif // LISTENLOG_H

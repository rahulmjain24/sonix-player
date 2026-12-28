#include "listenlog.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/core/utils.h"
#include "src/system/db/sqlite3.h"

// The database is opened for each piece of work and closed after it. That is
// about once a minute while music plays, and in between there is no descriptor
// open on the card to keep it from being unmounted, and no page cache held.

// Held for as long as the file is open, and while the waiting plays are taken
// off the list: whoever has it writes them all, in order.
static pthread_mutex_t db_lock = PTHREAD_MUTEX_INITIALIZER;
static char db_path[600];

// The row of the play written last, so that the next note of it updates that
// row. With db_lock held.
static unsigned row_generation;
static sqlite3_int64 row_id; // 0 while there is none

// ---------------------------------------------------------------------------
// the database
// ---------------------------------------------------------------------------

static bool exec(sqlite3 *db, const char *sql) {
	char *error = NULL;
	if (sqlite3_exec(db, sql, NULL, NULL, &error) != SQLITE_OK) {
		fprintf(stderr, "listenlog: %s\n", error ? error : "unknown error");
		sqlite3_free(error);
		return false;
	}
	return true;
}

static const char *const SCHEMA[] = {
	"CREATE TABLE IF NOT EXISTS TRACKS(id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, title TEXT, artist TEXT,"
	" album_artist TEXT, album TEXT, genre TEXT, year INT, duration INT)",

	// `played_at` is UTC and `utc_offset` what was added to it for the local
	// time: "at night" and "on the 3rd" are about the clock on the wall, which
	// the zone the player is in when the question is asked cannot give back.
	"CREATE TABLE IF NOT EXISTS PLAYS(id INTEGER PRIMARY KEY, track_id INT NOT NULL, played_at INT NOT NULL,"
	" utc_offset INT NOT NULL, listened INT NOT NULL)",

	"CREATE INDEX IF NOT EXISTS PLAYS_PLAYED_AT ON PLAYS(played_at)",
};

// With db_lock held.
static sqlite3 *open_db(void) {
	if (!db_path[0]) {
		return NULL;
	}
	sqlite3 *db = NULL;
	if (sqlite3_open(db_path, &db) != SQLITE_OK) {
		fprintf(stderr, "listenlog: cannot open %s: %s\n", db_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}
	sqlite3_busy_timeout(db, 1000);
	exec(db, "PRAGMA synchronous=NORMAL");
	exec(db, "PRAGMA journal_mode=TRUNCATE");
	exec(db, "PRAGMA cache_size=-64");
	for (size_t i = 0; i < sizeof(SCHEMA) / sizeof(SCHEMA[0]); i++) {
		if (!exec(db, SCHEMA[i])) {
			sqlite3_close(db);
			return NULL;
		}
	}
	return db;
}

static bool run(sqlite3 *db, sqlite3_stmt *stmt) {
	bool done = sqlite3_step(stmt) == SQLITE_DONE;
	if (!done) {
		fprintf(stderr, "listenlog: write failed: %s\n", sqlite3_errmsg(db));
	}
	sqlite3_finalize(stmt);
	return done;
}

static sqlite3_stmt *prepare(sqlite3 *db, const char *sql) {
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		fprintf(stderr, "listenlog: %s\n", sqlite3_errmsg(db));
		return NULL;
	}
	return stmt;
}

// The track's row, made or brought up to date with the tags it has now. One
// that already says the same is not written again.
static bool write_track(sqlite3 *db, const listenlog_play_t *p) {
	sqlite3_stmt *stmt = prepare(db, "INSERT INTO TRACKS(path, title, artist, album_artist, album, genre, year, duration)"
									 " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)"
									 " ON CONFLICT(path) DO UPDATE SET title = excluded.title, artist = excluded.artist,"
									 " album_artist = excluded.album_artist, album = excluded.album, genre = excluded.genre,"
									 " year = excluded.year, duration = excluded.duration"
									 " WHERE (title, artist, album_artist, album, genre, year, duration) IS NOT"
									 " (excluded.title, excluded.artist, excluded.album_artist, excluded.album,"
									 " excluded.genre, excluded.year, excluded.duration)");
	if (!stmt) {
		return false;
	}
	sqlite3_bind_text(stmt, 1, p->path, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 2, p->title, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 3, p->artist, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 4, p->album_artist, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 5, p->album, -1, SQLITE_STATIC);
	sqlite3_bind_text(stmt, 6, p->genre, -1, SQLITE_STATIC);
	sqlite3_bind_int(stmt, 7, p->year);
	sqlite3_bind_int(stmt, 8, p->duration);
	return run(db, stmt);
}

static bool insert_play(sqlite3 *db, const listenlog_play_t *p) {
	sqlite3_stmt *stmt = prepare(db, "INSERT INTO PLAYS(track_id, played_at, utc_offset, listened)"
									 " SELECT id, ?2, ?3, ?4 FROM TRACKS WHERE path = ?1");
	if (!stmt) {
		return false;
	}
	sqlite3_bind_text(stmt, 1, p->path, -1, SQLITE_STATIC);
	sqlite3_bind_int64(stmt, 2, p->played_at);
	sqlite3_bind_int(stmt, 3, p->utc_offset);
	sqlite3_bind_int(stmt, 4, p->listened);
	return run(db, stmt);
}

// By more than the row id, because the card may have been changed for another
// since the row was written, and that number is some other play there. Nothing
// matches then, and nothing is written.
static bool update_play(sqlite3 *db, const listenlog_play_t *p) {
	sqlite3_stmt *stmt = prepare(db, "UPDATE PLAYS SET listened = ?4 WHERE id = ?1 AND played_at = ?2 AND listened < ?4"
									 " AND track_id = (SELECT id FROM TRACKS WHERE path = ?3)");
	if (!stmt) {
		return false;
	}
	sqlite3_bind_int64(stmt, 1, row_id);
	sqlite3_bind_int64(stmt, 2, p->played_at);
	sqlite3_bind_text(stmt, 3, p->path, -1, SQLITE_STATIC);
	sqlite3_bind_int(stmt, 4, p->listened);
	return run(db, stmt);
}

// With db_lock held.
static void write_play(sqlite3 *db, const listenlog_play_t *p) {
	if (row_id && row_generation == p->generation) {
		update_play(db, p);
		return;
	}
	// Both rows or neither. A play that could not be written is tried again,
	// as a new row, by the next note of it.
	if (!exec(db, "BEGIN IMMEDIATE")) {
		return;
	}
	bool written = write_track(db, p) && insert_play(db, p);
	sqlite3_int64 id = sqlite3_last_insert_rowid(db);
	if (written && exec(db, "COMMIT")) {
		row_id = id;
		row_generation = p->generation;
	} else {
		exec(db, "ROLLBACK");
	}
}

// ---------------------------------------------------------------------------
// the writer
// ---------------------------------------------------------------------------

// The plays waiting to be written, oldest first. One entry per play: a newer
// note of the same one replaces it.
typedef struct entry {
	struct entry *next;
	listenlog_play_t play;
} entry_t;

static pthread_mutex_t waiting_lock = PTHREAD_MUTEX_INITIALIZER; // taken after db_lock, never before it
static pthread_cond_t waiting_wake = PTHREAD_COND_INITIALIZER;
static entry_t *waiting_first;
static entry_t *waiting_last;
static bool writer_started;

// With db_lock held.
static void write_waiting(void) {
	pthread_mutex_lock(&waiting_lock);
	entry_t *list = waiting_first;
	waiting_first = waiting_last = NULL;
	pthread_mutex_unlock(&waiting_lock);
	if (!list) {
		return;
	}
	sqlite3 *db = open_db();
	while (list) {
		entry_t *next = list->next;
		if (db) {
			write_play(db, &list->play);
		}
		free(list);
		list = next;
	}
	sqlite3_close(db);
}

void listenlog_flush(void) {
	pthread_mutex_lock(&db_lock);
	write_waiting();
	pthread_mutex_unlock(&db_lock);
}

static void *writer_main(void *arg) {
	(void)arg;
	thread_be_background("listening log");
	for (;;) {
		pthread_mutex_lock(&waiting_lock);
		while (!waiting_first) {
			pthread_cond_wait(&waiting_wake, &waiting_lock);
		}
		pthread_mutex_unlock(&waiting_lock);
		listenlog_flush();
	}
	return NULL;
}

void listenlog_note(const listenlog_play_t *play) {
	if (!play || !play->path[0]) {
		return;
	}
	pthread_mutex_lock(&waiting_lock);
	if (waiting_last && waiting_last->play.generation == play->generation) {
		waiting_last->play = *play;
	} else {
		entry_t *entry = malloc(sizeof(*entry));
		if (!entry) {
			pthread_mutex_unlock(&waiting_lock);
			return;
		}
		entry->next = NULL;
		entry->play = *play;
		if (waiting_last) {
			waiting_last->next = entry;
		} else {
			waiting_first = entry;
		}
		waiting_last = entry;
	}
	if (!writer_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, writer_main, NULL) == 0) {
			pthread_detach(thread);
			writer_started = true;
		}
	}
	pthread_cond_signal(&waiting_wake);
	pthread_mutex_unlock(&waiting_lock);
}

void listenlog_set_root(const char *card_root) {
	pthread_mutex_lock(&db_lock);
	write_waiting(); // for the card that is leaving
	if (!card_root || !card_root[0]) {
		db_path[0] = '\0';
	} else {
		// The folder is not made here: a play only gets this far once
		// library.db, beside this file, has counted it. Made by hand under a
		// mount point the card has not come back to, it would be on the
		// device's own flash.
		snprintf(db_path, sizeof(db_path), "%.500s/.local/listening.db", card_root);
	}
	pthread_mutex_unlock(&db_lock);
}

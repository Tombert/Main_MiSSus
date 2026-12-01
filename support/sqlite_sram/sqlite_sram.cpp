#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>
#include <errno.h>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <atomic>
#include <vector>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include "support/sqlite_sram/sqlite_sram.h"
#include "support/sqlite_sram/migrations.h"
#include "support/sram_store/sram_store.h"
#include "support/n64/n64.h"

#include "cfg.h"
#include "hardware.h"
#include "file_io.h"
#include "user_io.h"
#include "miniz.h"

#if SQLITE_SRAM_SNAPSHOTS
#include <sqlite3.h>

#define SQLITE_SRAM_MAX_SLOTS      16
#define SQLITE_SRAM_HISTORY_LIMIT  50
#define SQLITE_SRAM_RETRY_MS       60000
#define SQLITE_SRAM_QUIET_MS       400    // a save is complete once writes stop for this long
#define SQLITE_SRAM_MAX_DEFER_MS   30000  // snapshot anyway if writes never stop

struct sqlite_sram_slot_t
{
	bool enabled = false;
	bool dirty = false;
	uint32_t flush_timer = 0;
	uint32_t force_timer = 0;
	fileTYPE *img = nullptr;
	char save_path[2048] = {};
	char db_path[2080] = {};
};

struct sqlite_sram_autosave_t
{
	bool scanned = false;
	bool found = false;
	bool ex = false;
	uint32_t timer = 0;
	char opt[32] = {};
	char label[96] = {};
};

static sqlite_sram_slot_t g_slots[SQLITE_SRAM_MAX_SLOTS] = {};
static sqlite_sram_autosave_t g_autosave = {};
static int g_ui_slot = -1; // save the menus act on, -1: first one

static uint32_t sqlite_sram_interval_ms()
{
	uint32_t interval_sec = cfg.sqlite_sram_autosave_interval;
	if (!interval_sec) interval_sec = 300;
	if (interval_sec > (UINT32_MAX / 1000)) interval_sec = UINT32_MAX / 1000;
	return interval_sec * 1000;
}

static int64_t sqlite_sram_timestamp_ms()
{
	struct timespec ts = {};
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint32_t sqlite_sram_crc32(const uint8_t *data, size_t size)
{
	if (!data || !size) return 0;
	return (uint32_t)mz_crc32(MZ_CRC32_INIT, data, size);
}

static bool sqlite_sram_exec(sqlite3 *db, const char *sql)
{
	char *err = nullptr;
	int rc = sqlite3_exec(db, sql, 0, 0, &err);
	if (rc != SQLITE_OK)
	{
		fprintf(stderr, "SQLite SRAM sqlite error: %s [%s]\n", err ? err : "(unknown)", sql);
		if (err) sqlite3_free(err);
		return false;
	}
	return true;
}

static bool sqlite_sram_table_exists(sqlite3 *db, const char *name, bool *exists)
{
	if (!db || !name || !exists) return false;
	*exists = false;

	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1 LIMIT 1;", -1, &stmt, 0) != SQLITE_OK)
	{
		return false;
	}

	sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
	const int rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) *exists = true;
	else if (rc != SQLITE_DONE)
	{
		sqlite3_finalize(stmt);
		return false;
	}

	sqlite3_finalize(stmt);
	return true;
}

static bool sqlite_sram_column_exists(sqlite3 *db, const char *table, const char *column, bool *exists)
{
	if (!db || !table || !column || !exists) return false;
	*exists = false;

	char sql[256] = {};
	snprintf(sql, sizeof(sql), "PRAGMA table_info(%s);", table);

	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, 0) != SQLITE_OK)
	{
		return false;
	}

	while (1)
	{
		const int rc = sqlite3_step(stmt);
		if (rc == SQLITE_DONE) break;
		if (rc != SQLITE_ROW)
		{
			sqlite3_finalize(stmt);
			return false;
		}

		const unsigned char *name = sqlite3_column_text(stmt, 1);
		if (name && !strcmp((const char*)name, column))
		{
			*exists = true;
			break;
		}
	}

	sqlite3_finalize(stmt);
	return true;
}

static bool sqlite_sram_migration_applied(sqlite3 *db, const char *name, bool *applied)
{
	if (!db || !name || !applied) return false;
	*applied = false;

	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, "SELECT 1 FROM schema_migrations WHERE name = ?1 LIMIT 1;", -1, &stmt, 0) != SQLITE_OK)
	{
		return false;
	}

	sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
	const int rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW) *applied = true;
	else if (rc != SQLITE_DONE)
	{
		sqlite3_finalize(stmt);
		return false;
	}

	sqlite3_finalize(stmt);
	return true;
}

static bool sqlite_sram_record_migration(sqlite3 *db, const char *name)
{
	if (!db || !name) return false;

	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, "INSERT INTO schema_migrations(name, applied_ts_ms) VALUES(?1, ?2);", -1, &stmt, 0) != SQLITE_OK)
	{
		return false;
	}

	sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 2, sqlite_sram_timestamp_ms());
	const int rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	return rc == SQLITE_DONE;
}

static bool sqlite_sram_apply_migrations(sqlite3 *db)
{
	if (!db) return false;

	if (!sqlite_sram_exec(db, "CREATE TABLE IF NOT EXISTS schema_migrations (name TEXT PRIMARY KEY, applied_ts_ms INTEGER NOT NULL);")) return false;

	std::vector<const sqlite_sram_migration_t*> ordered;
	ordered.reserve(g_sqlite_sram_migrations_count);
	for (size_t i = 0; i < g_sqlite_sram_migrations_count; i++)
	{
		ordered.push_back(&g_sqlite_sram_migrations[i]);
	}

	std::sort(ordered.begin(), ordered.end(), [](const sqlite_sram_migration_t *a, const sqlite_sram_migration_t *b)
	{
		return strcmp(a->name, b->name) < 0;
	});

	for (size_t i = 1; i < ordered.size(); i++)
	{
		if (!strcmp(ordered[i - 1]->name, ordered[i]->name))
		{
			fprintf(stderr, "SQLite SRAM migration error: duplicate migration name %s\n", ordered[i]->name);
			return false;
		}
	}

	for (const sqlite_sram_migration_t *migration : ordered)
	{
		bool applied = false;
		if (!sqlite_sram_migration_applied(db, migration->name, &applied))
		{
			fprintf(stderr, "SQLite SRAM migration error: failed to query %s\n", migration->name);
			return false;
		}
		if (applied) continue;

		if (!sqlite_sram_exec(db, "BEGIN IMMEDIATE;")) return false;
		bool ok = sqlite_sram_exec(db, migration->sql);
		if (ok) ok = sqlite_sram_record_migration(db, migration->name);
		if (ok) ok = sqlite_sram_exec(db, "COMMIT;");
		if (!ok)
		{
			sqlite_sram_exec(db, "ROLLBACK;");
			fprintf(stderr, "SQLite SRAM migration error: failed applying %s\n", migration->name);
			return false;
		}

		fprintf(stderr, "SQLite SRAM migration applied: %s\n", migration->name);
	}

	return true;
}

static bool sqlite_sram_prepare_db(sqlite3 *db)
{
	if (!sqlite_sram_exec(db, "PRAGMA journal_mode=PERSIST;")) return false;
	if (!sqlite_sram_exec(db, "PRAGMA synchronous=FULL;")) return false;
	if (!sqlite_sram_exec(db, "PRAGMA auto_vacuum=NONE;")) return false;
	if (!sqlite_sram_exec(db, "PRAGMA temp_store=MEMORY;")) return false;
	if (!sqlite_sram_exec(db, "PRAGMA journal_size_limit=1048576;")) return false;
	return sqlite_sram_apply_migrations(db);
}

// Takes an absolute path: getFullPath() uses a shared buffer and is main thread only.
static bool sqlite_sram_open_db_full(const char *full_db_path, sqlite3 **db)
{
	if (!full_db_path || !full_db_path[0] || !db) return false;

	sqlite3 *tmp_db = nullptr;
	int rc = sqlite3_open_v2(full_db_path, &tmp_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, 0);
	if (rc != SQLITE_OK)
	{
		fprintf(stderr, "SQLite SRAM sqlite error: cannot open %s\n", full_db_path);
		if (tmp_db) sqlite3_close(tmp_db);
		return false;
	}

	sqlite3_busy_timeout(tmp_db, 10000);
	if (!sqlite_sram_prepare_db(tmp_db))
	{
		sqlite3_close(tmp_db);
		return false;
	}

	*db = tmp_db;
	return true;
}

static bool sqlite_sram_open_db(const char *db_path, sqlite3 **db)
{
	if (!db_path || !db_path[0] || !db) return false;

	char full_db_path[2100] = {};
	snprintf(full_db_path, sizeof(full_db_path), "%s", getFullPath(db_path));
	return sqlite_sram_open_db_full(full_db_path, db);
}

static bool sqlite_sram_latest_matches(sqlite3 *db, const std::vector<uint8_t> &data, bool *matches)
{
	if (!db || !matches) return false;
	*matches = false;

	const uint32_t data_crc = sqlite_sram_crc32(data.data(), data.size());

	bool have_crc32 = false;
	if (!sqlite_sram_column_exists(db, "snapshots", "crc32", &have_crc32))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check crc32 column for dedupe; assuming changed.\n");
		return true;
	}
	if (!have_crc32) return true;

	bool have_tombstones = false;
	if (!sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check tombstone table for dedupe, proceeding without tombstone filter.\n");
		have_tombstones = false;
	}

	const char *latest_sql = have_tombstones
		? "SELECT crc32, sram FROM snapshots s WHERE NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) ORDER BY id DESC LIMIT 1;"
		: "SELECT crc32, sram FROM snapshots ORDER BY id DESC LIMIT 1;";

	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, latest_sql, -1, &stmt, 0) != SQLITE_OK)
	{
		return false;
	}

	int rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW)
	{
		const uint32_t stored_crc = (uint32_t)sqlite3_column_int64(stmt, 0);
		const int blob_size = sqlite3_column_bytes(stmt, 1);
		const void *blob = sqlite3_column_blob(stmt, 1);
		if (stored_crc == data_crc && blob_size == (int)data.size() && (!blob_size || (blob && !memcmp(blob, data.data(), blob_size))))
		{
			*matches = true;
		}
	}
	else if (rc != SQLITE_DONE)
	{
		sqlite3_finalize(stmt);
		return false;
	}

	sqlite3_finalize(stmt);
	return true;
}

struct sqlite_sram_import_t
{
	int64_t mtime_ms;
	int64_t size;
};

static bool sqlite_sram_record_import(sqlite3 *db, const sqlite_sram_import_t &import)
{
	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, "INSERT INTO save_imports(mtime_ms, size, ts_ms) VALUES(?1, ?2, ?3);", -1, &stmt, 0) != SQLITE_OK) return false;
	sqlite3_bind_int64(stmt, 1, import.mtime_ms);
	sqlite3_bind_int64(stmt, 2, import.size);
	sqlite3_bind_int64(stmt, 3, sqlite_sram_timestamp_ms());
	const int rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	return rc == SQLITE_DONE;
}

// If import is given it is recorded in the same transaction as the snapshot.
static bool sqlite_sram_insert(sqlite3 *db, const std::vector<uint8_t> &data, const sqlite_sram_import_t *import = nullptr)
{
	if (!db) return false;
	if (!sqlite_sram_exec(db, "BEGIN IMMEDIATE;")) return false;

	const uint32_t data_crc = sqlite_sram_crc32(data.data(), data.size());
	bool have_crc32 = false;
	if (!sqlite_sram_column_exists(db, "snapshots", "crc32", &have_crc32))
	{
		sqlite_sram_exec(db, "ROLLBACK;");
		return false;
	}

	bool ok = true;
	sqlite3_stmt *stmt = nullptr;
	const char *insert_sql = have_crc32
		? "INSERT INTO snapshots(ts_ms, crc32, sram) VALUES(?, ?, ?);"
		: "INSERT INTO snapshots(ts_ms, sram) VALUES(?, ?);";
	if (sqlite3_prepare_v2(db, insert_sql, -1, &stmt, 0) != SQLITE_OK)
	{
		ok = false;
	}
	else
	{
		sqlite3_bind_int64(stmt, 1, sqlite_sram_timestamp_ms());
		if (have_crc32)
		{
			sqlite3_bind_int64(stmt, 2, data_crc);
			sqlite3_bind_blob(stmt, 3, data.data(), (int)data.size(), SQLITE_TRANSIENT);
		}
		else
		{
			sqlite3_bind_blob(stmt, 2, data.data(), (int)data.size(), SQLITE_TRANSIENT);
		}
		const int rc = sqlite3_step(stmt);
		ok = (rc == SQLITE_DONE);
		sqlite3_finalize(stmt);
	}

	if (ok)
	{
		char sql[320] = {};
		snprintf(sql, sizeof(sql),
			"DELETE FROM snapshots "
			"WHERE tag IS NULL "
			"AND id NOT IN (SELECT id FROM snapshots WHERE tag IS NULL ORDER BY id DESC LIMIT %d);",
				SQLITE_SRAM_HISTORY_LIMIT);
		if (!sqlite_sram_exec(db, sql)) ok = false;
	}

	bool have_tombstones = false;
	if (ok && !sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check tombstone table, skipping tombstone GC.\n");
		have_tombstones = false;
	}
	if (ok && have_tombstones && !sqlite_sram_exec(db, "DELETE FROM snapshots WHERE id IN (SELECT snapshot_id FROM snapshot_tombstones);")) ok = false;
	if (ok && have_tombstones && !sqlite_sram_exec(db, "DELETE FROM snapshot_tombstones WHERE snapshot_id NOT IN (SELECT id FROM snapshots);")) ok = false;
	if (ok && import) ok = sqlite_sram_record_import(db, *import);
	if (ok && !sqlite_sram_exec(db, "COMMIT;")) ok = false;

	if (!ok)
	{
		sqlite_sram_exec(db, "ROLLBACK;");
		return false;
	}

	return true;
}

static bool sqlite_sram_load_latest(const char *db_path, int expected_size, std::vector<uint8_t> &data, bool *found)
{
	if (!db_path || !found) return false;
	*found = false;
	data.clear();

	char full_db_path[2100] = {};
	snprintf(full_db_path, sizeof(full_db_path), "%s", getFullPath(db_path));

	struct stat st = {};
	if (stat(full_db_path, &st) < 0)
	{
		return true;
	}

	sqlite3 *db = nullptr;
	int rc = sqlite3_open_v2(full_db_path, &db, SQLITE_OPEN_READONLY, 0);
	if (rc != SQLITE_OK)
	{
		if (db) sqlite3_close(db);
		db = nullptr;
		rc = sqlite3_open_v2(full_db_path, &db, SQLITE_OPEN_READWRITE, 0);
	}
	if (rc != SQLITE_OK)
	{
		fprintf(stderr, "SQLite SRAM sqlite error: cannot open for load %s\n", full_db_path);
		if (db) sqlite3_close(db);
		return false;
	}

	sqlite3_stmt *stmt = nullptr;
	bool ok = true;
	bool have_crc32 = false;
	if (!sqlite_sram_column_exists(db, "snapshots", "crc32", &have_crc32))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check crc32 column for load %s; proceeding without crc validation.\n", db_path);
		have_crc32 = false;
	}

	bool have_tombstones = false;
	if (!sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check tombstone table for load %s, proceeding without tombstone filter.\n", db_path);
		have_tombstones = false;
	}

	const char *load_sql = nullptr;
	if (have_crc32)
	{
		load_sql = have_tombstones
			? "SELECT id, sram, crc32 FROM snapshots s WHERE NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) ORDER BY id DESC;"
			: "SELECT id, sram, crc32 FROM snapshots ORDER BY id DESC;";
	}
	else
	{
		load_sql = have_tombstones
			? "SELECT id, sram, NULL FROM snapshots s WHERE NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) ORDER BY id DESC;"
			: "SELECT id, sram, NULL FROM snapshots ORDER BY id DESC;";
	}
	if (sqlite3_prepare_v2(db, load_sql, -1, &stmt, 0) != SQLITE_OK)
	{
		fprintf(stderr, "SQLite SRAM sqlite error: failed preparing load query for %s (%s)\n", db_path, sqlite3_errmsg(db));
		ok = false;
	}
	else
	{
		bool have_candidate = false;
		int64_t best_row_id = 0;
		int best_size = -1;
		uint32_t best_crc = 0;
		std::vector<uint8_t> best_data;

		while (1)
		{
			const int step_rc = sqlite3_step(stmt);
			if (step_rc == SQLITE_DONE) break;
			if (step_rc != SQLITE_ROW)
			{
				ok = false;
				break;
			}

				const int64_t row_id = sqlite3_column_int64(stmt, 0);
				const int blob_size = sqlite3_column_bytes(stmt, 1);
				const uint8_t *blob = (const uint8_t*)sqlite3_column_blob(stmt, 1);
				const bool crc_is_null = (sqlite3_column_type(stmt, 2) == SQLITE_NULL);
				const uint32_t stored_crc = (uint32_t)sqlite3_column_int64(stmt, 2);

			if (blob_size > 0 && !blob)
			{
				fprintf(stderr, "SQLite SRAM load skip: %s row=%lld (null blob)\n", db_path, (long long)row_id);
				continue;
			}

				const uint32_t calc_crc = sqlite_sram_crc32(blob, blob_size > 0 ? (size_t)blob_size : 0);
				if (have_crc32 && !crc_is_null && calc_crc != stored_crc)
				{
					fprintf(stderr, "SQLite SRAM load skip: %s row=%lld crc mismatch stored=%08X calc=%08X\n",
						db_path, (long long)row_id, stored_crc, calc_crc);
				continue;
			}

			if (expected_size <= 0)
			{
				if (blob_size > 0) best_data.assign(blob, blob + blob_size);
				else best_data.clear();
				best_row_id = row_id;
				best_size = blob_size;
				best_crc = stored_crc;
				have_candidate = true;
				break;
			}

			if (blob_size == expected_size)
			{
				if (blob_size > 0) best_data.assign(blob, blob + blob_size);
				else best_data.clear();
				best_row_id = row_id;
				best_size = blob_size;
				best_crc = stored_crc;
				have_candidate = true;
				break;
			}

			if (!have_candidate || blob_size > best_size)
			{
				if (blob_size > 0) best_data.assign(blob, blob + blob_size);
				else best_data.clear();
				best_row_id = row_id;
				best_size = blob_size;
				best_crc = stored_crc;
				have_candidate = true;
			}
		}

		if (have_candidate)
		{
			data.swap(best_data);
			*found = true;
				if (expected_size > 0 && best_size != expected_size)
				{
					fprintf(stderr, "SQLite SRAM load row fallback: %s row=%lld (%d bytes, expected=%d, crc=%08X)\n",
						db_path, (long long)best_row_id, best_size, expected_size, best_crc);
				}
				else
				{
					if (have_crc32)
					{
						fprintf(stderr, "SQLite SRAM load row: %s row=%lld (%d bytes, crc=%08X)\n",
							db_path, (long long)best_row_id, best_size, best_crc);
					}
					else
					{
						fprintf(stderr, "SQLite SRAM load row: %s row=%lld (%d bytes, no-crc)\n",
							db_path, (long long)best_row_id, best_size);
					}
				}
			}
		else if (ok && !*found)
		{
			fprintf(stderr, "SQLite SRAM load: no valid rows in %s\n", db_path);
		}
		sqlite3_finalize(stmt);
	}

	sqlite3_close(db);
	return ok;
}

static bool sqlite_sram_read_image(fileTYPE *img, std::vector<uint8_t> &data)
{
	if (!img || !img->filp) return false;
	if (img->size < 0 || img->size > INT_MAX) return false;

	const __off64_t old_offset = img->offset;
	const int image_size = (int)img->size;
	data.resize(image_size);

	bool ok = false;
	if (FileSeek(img, 0, SEEK_SET))
	{
		if (image_size > 0)
		{
			const int read_size = FileReadAdv(img, data.data(), image_size, -1);
			ok = (read_size == image_size);
		}
		else
		{
			ok = true;
		}
	}

	FileSeek(img, old_offset, SEEK_SET);
	if (!ok) data.clear();
	return ok;
}

static bool sqlite_sram_write_image(fileTYPE *img, const uint8_t *data, size_t size)
{
	if (!img || !img->filp) return false;
	if (!FileSeek(img, 0, SEEK_SET)) return false;

	if (size)
	{
		const int write_size = FileWriteAdv(img, (void*)data, (int)size, -1);
		if (write_size != (int)size) return false;
	}

	return FileSeek(img, 0, SEEK_SET);
}

static bool sqlite_sram_fill_ff(fileTYPE *img, int total_bytes)
{
	if (!img || !img->filp || total_bytes <= 0) return false;
	if (!FileSeek(img, 0, SEEK_SET)) return false;

	static uint8_t ff_buf[4096] = {};
	static bool ff_init = false;
	if (!ff_init)
	{
		memset(ff_buf, 0xFF, sizeof(ff_buf));
		ff_init = true;
	}

	int remaining = total_bytes;
	while (remaining > 0)
	{
		int chunk = (remaining > (int)sizeof(ff_buf)) ? (int)sizeof(ff_buf) : remaining;
		if (FileWriteAdv(img, ff_buf, chunk, -1) != chunk) return false;
		remaining -= chunk;
	}

	return FileSeek(img, 0, SEEK_SET);
}

static bool sqlite_sram_split_parent_and_name(const char *path, char *parent_out, size_t parent_len, char *name_out, size_t name_len)
{
	if (!path || !path[0] || !parent_out || !parent_len || !name_out || !name_len) return false;
	parent_out[0] = 0;
	name_out[0] = 0;

	const char *slash = strrchr(path, '/');
	if (!slash)
	{
		snprintf(parent_out, parent_len, ".");
		snprintf(name_out, name_len, "%s", path);
		return name_out[0] != 0;
	}

	if (!slash[1]) return false;
	const size_t parent_sz = (size_t)(slash - path);
	if (parent_sz >= parent_len) return false;
	memcpy(parent_out, path, parent_sz);
	parent_out[parent_sz] = 0;
	if (!parent_out[0]) snprintf(parent_out, parent_len, "/");
	snprintf(name_out, name_len, "%s", slash + 1);
	return name_out[0] != 0;
}

static bool sqlite_sram_build_import_paths(const char *save_path,
	char *import_dir, size_t import_dir_len,
	char *done_dir, size_t done_dir_len,
	char *import_save_path, size_t import_save_path_len,
	char *done_save_path, size_t done_save_path_len)
{
	if (!save_path || !save_path[0] || !import_dir || !done_dir || !import_save_path || !done_save_path) return false;

	char parent[2080] = {};
	char name[256] = {};
	if (!sqlite_sram_split_parent_and_name(save_path, parent, sizeof(parent), name, sizeof(name))) return false;

	if (snprintf(import_dir, import_dir_len, "%s/import", parent) >= (int)import_dir_len) return false;
	if (snprintf(done_dir, done_dir_len, "%s/done", import_dir) >= (int)done_dir_len) return false;
	if (snprintf(import_save_path, import_save_path_len, "%s/%s", import_dir, name) >= (int)import_save_path_len) return false;
	if (snprintf(done_save_path, done_save_path_len, "%s/%s", done_dir, name) >= (int)done_save_path_len) return false;

	return true;
}

static bool sqlite_sram_move_import_to_done(const char *import_save_path, const char *done_save_path)
{
	if (!import_save_path || !import_save_path[0] || !done_save_path || !done_save_path[0]) return false;

	char full_import_path[2100] = {};
	char full_done_path[2100] = {};
	snprintf(full_import_path, sizeof(full_import_path), "%s", getFullPath(import_save_path));
	snprintf(full_done_path, sizeof(full_done_path), "%s", getFullPath(done_save_path));

	if (!rename(full_import_path, full_done_path)) return true;

	const int first_errno = errno;

	char done_save_path_alt[2080] = {};
	char full_done_path_alt[2100] = {};
	snprintf(done_save_path_alt, sizeof(done_save_path_alt), "%s.%lld", done_save_path, (long long)sqlite_sram_timestamp_ms());
	snprintf(full_done_path_alt, sizeof(full_done_path_alt), "%s", getFullPath(done_save_path_alt));
	if (!rename(full_import_path, full_done_path_alt)) return true;

	fprintf(stderr, "SQLite SRAM import warning: failed to archive imported save %s -> %s (%s)\n",
		import_save_path, done_save_path, strerror(first_errno));
	return false;
}

static bool sqlite_sram_import_queued_save(const char *save_path, const char *db_path)
{
	if (!save_path || !save_path[0] || !db_path || !db_path[0]) return true;

	char import_dir[2080] = {};
	char done_dir[2080] = {};
	char import_save_path[2080] = {};
	char done_save_path[2080] = {};
	if (!sqlite_sram_build_import_paths(save_path,
		import_dir, sizeof(import_dir),
		done_dir, sizeof(done_dir),
		import_save_path, sizeof(import_save_path),
		done_save_path, sizeof(done_save_path)))
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to build import paths for %s\n", save_path);
		return false;
	}

	if (!FileExists(import_save_path, 0)) return true;

	if (!PathIsDir(import_dir, 0) && !FileCreatePath(import_dir))
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to create import dir %s\n", import_dir);
		return false;
	}
	if (!PathIsDir(done_dir, 0) && !FileCreatePath(done_dir))
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to create done dir %s\n", done_dir);
		return false;
	}

	fileTYPE import_file = {};
	if (!FileOpenEx(&import_file, import_save_path, O_RDONLY))
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to open import save %s\n", import_save_path);
		return false;
	}

	if (import_file.size < 0 || import_file.size > INT_MAX)
	{
		fprintf(stderr, "SQLite SRAM import warning: invalid import save size %lld for %s\n",
			(long long)import_file.size, import_save_path);
		FileClose(&import_file);
		return false;
	}

	const int import_size = (int)import_file.size;
	std::vector<uint8_t> import_data((size_t)import_size);
	bool read_ok = true;
	if (import_size > 0)
	{
		const int read_size = FileReadAdv(&import_file, import_data.data(), import_size, -1);
		read_ok = (read_size == import_size);
	}
	FileClose(&import_file);
	if (!read_ok)
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to read import save %s\n", import_save_path);
		return false;
	}

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(db_path, &db))
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to open sqlite DB %s\n", db_path);
		return false;
	}

	const bool inserted = sqlite_sram_insert(db, import_data);
	sqlite3_close(db);
	if (!inserted)
	{
		fprintf(stderr, "SQLite SRAM import warning: failed to insert import save %s into %s\n", import_save_path, db_path);
		return false;
	}

	if (!sqlite_sram_move_import_to_done(import_save_path, done_save_path))
	{
		fprintf(stderr, "SQLite SRAM import warning: imported save but failed to move to done folder: %s\n", import_save_path);
		return false;
	}

	fprintf(stderr, "SQLite SRAM imported save: %s -> %s (%d bytes)\n", import_save_path, db_path, import_size);
	return true;
}

static bool sqlite_sram_query_int64(sqlite3 *db, const char *sql, const sqlite_sram_import_t *import, int64_t *out)
{
	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, 0) != SQLITE_OK) return false;
	if (import)
	{
		sqlite3_bind_int64(stmt, 1, import->mtime_ms);
		sqlite3_bind_int64(stmt, 2, import->size);
	}
	const bool ok = (sqlite3_step(stmt) == SQLITE_ROW);
	if (ok) *out = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	return ok;
}

// True if any stored snapshot (tombstoned or not) has exactly this content.
static bool sqlite_sram_has_content(sqlite3 *db, const std::vector<uint8_t> &data, bool *has)
{
	*has = false;
	sqlite3_stmt *stmt = nullptr;
	if (sqlite3_prepare_v2(db, "SELECT 1 FROM snapshots WHERE crc32 = ?1 AND sram = ?2 LIMIT 1;", -1, &stmt, 0) != SQLITE_OK) return false;
	sqlite3_bind_int64(stmt, 1, sqlite_sram_crc32(data.data(), data.size()));
	sqlite3_bind_blob(stmt, 2, data.data(), (int)data.size(), SQLITE_STATIC);
	const int rc = sqlite3_step(stmt);
	*has = (rc == SQLITE_ROW);
	sqlite3_finalize(stmt);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

// Import the plain save file next to the DB, once per version of that file:
// - a file (mtime + size) that was already imported is never imported again;
// - with snapshots present, the file must be newer than all of them.
static bool sqlite_sram_import_save_file(const char *save_path, const char *db_path)
{
	char full_path[2100] = {};
	snprintf(full_path, sizeof(full_path), "%s", getFullPath(save_path));

	struct stat st = {};
	if (stat(full_path, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return true;
	if (st.st_size > INT_MAX) return false;

	sqlite_sram_import_t import = {};
	import.mtime_ms = (int64_t)st.st_mtime * 1000;
	import.size = st.st_size;

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(db_path, &db)) return false;

	int64_t imported = 0, ever_imported = 0, snapshots = 0, newest_ms = 0;
	bool ok = sqlite_sram_query_int64(db, "SELECT COUNT(*) FROM save_imports WHERE mtime_ms = ?1 AND size = ?2;", &import, &imported)
		&& sqlite_sram_query_int64(db, "SELECT COUNT(*) FROM save_imports;", nullptr, &ever_imported)
		&& sqlite_sram_query_int64(db, "SELECT COUNT(*) FROM snapshots;", nullptr, &snapshots)
		&& sqlite_sram_query_int64(db, "SELECT COALESCE(MAX(ts_ms), 0) FROM snapshots;", nullptr, &newest_ms);

	if (!ok || imported || (snapshots && import.mtime_ms <= newest_ms))
	{
		sqlite3_close(db);
		return ok;
	}

	std::vector<uint8_t> data((size_t)st.st_size);
	fileTYPE file = {};
	ok = FileOpenEx(&file, save_path, O_RDONLY, 0, 0);
	if (ok)
	{
		ok = (FileReadAdv(&file, data.data(), (int)data.size(), -1) == (int)data.size());
		FileClose(&file);
	}

	// DBs from before imports were tracked: the file may already be in the history,
	// and snapshot times can't be trusted if the clock wasn't set (no RTC).
	// Otherwise, only skip content that is already the current save.
	bool known = false;
	if (ok && snapshots)
	{
		ok = ever_imported ? sqlite_sram_latest_matches(db, data, &known) : sqlite_sram_has_content(db, data, &known);
	}

	if (ok) ok = known ? sqlite_sram_record_import(db, import) : sqlite_sram_insert(db, data, &import);
	sqlite3_close(db);

	if (ok && !known) fprintf(stderr, "SQLite SRAM imported: %s (%d bytes)\n", save_path, (int)data.size());
	return ok;
}

static bool sqlite_sram_write_binary_file(const char *path, const std::vector<uint8_t> &data)
{
	if (!path || !path[0]) return false;

	static uint8_t empty = 0;
	void *ptr = data.empty() ? (void*)&empty : (void*)data.data();
	const int size = (int)data.size();
	const int written = FileSave(path, ptr, size);
	return written == size;
}

static bool sqlite_sram_export_latest_slot(uint8_t slot)
{
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return false;

	sqlite_sram_slot_t &state = g_slots[slot];
	if (!state.enabled || !state.save_path[0] || !state.db_path[0]) return false;

	std::vector<uint8_t> latest;
	bool found = false;
	if (!sqlite_sram_load_latest(state.db_path, 0, latest, &found))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed to load latest snapshot for %s\n", state.save_path);
		return false;
	}
	if (!found)
	{
		fprintf(stderr, "SQLite SRAM export warning: no snapshot rows to export for %s\n", state.save_path);
		return false;
	}

	char parent[2080] = {};
	char name[256] = {};
	if (!sqlite_sram_split_parent_and_name(state.save_path, parent, sizeof(parent), name, sizeof(name)))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed splitting save path %s\n", state.save_path);
		return false;
	}

	char export_dir[2080] = {};
	char archive_dir[2080] = {};
	char export_path[2080] = {};
	char archive_path[2200] = {};
	if (snprintf(export_dir, sizeof(export_dir), "%s/export", parent) >= (int)sizeof(export_dir)) return false;
	if (snprintf(archive_dir, sizeof(archive_dir), "%s/archive", export_dir) >= (int)sizeof(archive_dir)) return false;
	if (snprintf(export_path, sizeof(export_path), "%s/%s", export_dir, name) >= (int)sizeof(export_path)) return false;

	const char *ext = strrchr(name, '.');
	const int64_t ts_ms = sqlite_sram_timestamp_ms();
	if (ext && ext > name && ext[1])
	{
		const int stem_len = (int)(ext - name);
		if (snprintf(archive_path, sizeof(archive_path), "%s/%.*s_%lld%s", archive_dir, stem_len, name, (long long)ts_ms, ext) >= (int)sizeof(archive_path)) return false;
	}
	else
	{
		if (snprintf(archive_path, sizeof(archive_path), "%s/%s_%lld", archive_dir, name, (long long)ts_ms) >= (int)sizeof(archive_path)) return false;
	}

	if (!PathIsDir(export_dir, 0) && !FileCreatePath(export_dir))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed to create export dir %s\n", export_dir);
		return false;
	}
	if (!PathIsDir(archive_dir, 0) && !FileCreatePath(archive_dir))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed to create archive dir %s\n", archive_dir);
		return false;
	}

	if (!sqlite_sram_write_binary_file(export_path, latest))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed writing export save %s\n", export_path);
		return false;
	}
	if (!sqlite_sram_write_binary_file(archive_path, latest))
	{
		fprintf(stderr, "SQLite SRAM export warning: failed writing export archive save %s\n", archive_path);
		return false;
	}

	fprintf(stderr, "SQLite SRAM exported: %s and %s (%d bytes)\n", export_path, archive_path, (int)latest.size());
	return true;
}

static bool sqlite_sram_run_db_migrations(const char *db_path)
{
	if (!db_path || !db_path[0]) return false;
	if (!FileExists(db_path, 0)) return true;

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(db_path, &db))
	{
		fprintf(stderr, "SQLite SRAM migration warning: failed to apply migrations to %s\n", db_path);
		return false;
	}

	sqlite3_close(db);
	return true;
}

static void sqlite_sram_configure_slot(uint8_t slot, fileTYPE *img, const char *save_path)
{
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return;

	sqlite_sram_slot_t &state = g_slots[slot];
	memset(&state, 0, sizeof(state));
	if (g_ui_slot == slot) g_ui_slot = -1;
	state.img = img;

	if (!save_path || !save_path[0]) return;

	state.enabled = true;
	snprintf(state.save_path, sizeof(state.save_path), "%s", save_path);
	snprintf(state.db_path, sizeof(state.db_path), "%s.sqlite3", save_path);
}

static bool sqlite_sram_any_slot_enabled()
{
	for (uint8_t i = 0; i < SQLITE_SRAM_MAX_SLOTS; i++)
	{
		if (g_slots[i].enabled) return true;
	}
	return false;
}

static bool sqlite_sram_ci_contains(const char *text, const char *needle)
{
	if (!text || !needle || !needle[0]) return false;

	for (size_t i = 0; text[i]; i++)
	{
		size_t j = 0;
		while (needle[j] && text[i + j] && (tolower((unsigned char)text[i + j]) == tolower((unsigned char)needle[j]))) j++;
		if (!needle[j]) return true;
	}

	return false;
}

static int sqlite_sram_export_trigger_score(const char *label)
{
	if (!label || !label[0]) return -1000;

	const bool has_load = sqlite_sram_ci_contains(label, "load") || sqlite_sram_ci_contains(label, "restore");
	if (has_load) return -1000;

	const bool has_save = sqlite_sram_ci_contains(label, "save");
	const bool has_write = sqlite_sram_ci_contains(label, "write");
	const bool has_sram = sqlite_sram_ci_contains(label, "sram");
	const bool has_nvram = sqlite_sram_ci_contains(label, "nvram");
	const bool has_backup_ram = sqlite_sram_ci_contains(label, "backup ram");
	const bool has_memory_card = sqlite_sram_ci_contains(label, "memory card") || sqlite_sram_ci_contains(label, "memcard");
	const bool has_save_ram = sqlite_sram_ci_contains(label, "save ram");
	const bool has_storage = has_sram || has_nvram || has_backup_ram || has_memory_card || has_save_ram;

	if (!(has_save || has_write)) return -1000;
	if (!(has_storage || has_sram || has_nvram)) return -1000;

	int score = 0;
	if (has_save) score += 100;
	if (has_write) score += 80;
	if (has_sram) score += 30;
	if (has_nvram) score += 30;
	if (has_backup_ram) score += 30;
	if (has_memory_card) score += 20;
	if (has_save_ram) score += 20;

	if (sqlite_sram_ci_contains(label, "state")) score -= 80;
	if (sqlite_sram_ci_contains(label, "setting")) score -= 80;
	if (sqlite_sram_ci_contains(label, "config")) score -= 80;

	return score;
}

static bool sqlite_sram_find_export_trigger(char *opt_out, size_t opt_size, bool *ex_out, char *label_out, size_t label_size)
{
	int best_score = -1000;
	char best_opt[32] = {};
	char best_label[96] = {};
	bool best_ex = false;

	for (int i = 2;; i++)
	{
		char *entry = user_io_get_confstr(i);
		if (!entry) break;

		while ((entry[0] == 'H' || entry[0] == 'D' || entry[0] == 'h' || entry[0] == 'd') && strlen(entry) > 2) entry += 2;
		if (entry[0] == 'P' && strlen(entry) > 2 && entry[2] != ',') entry += 2;

		if (!(entry[0] == 'T' || entry[0] == 't' || entry[0] == 'R' || entry[0] == 'r')) continue;

		char label[256] = {};
		substrcpy(label, entry, 1);
		int score = sqlite_sram_export_trigger_score(label);
		if (score <= -1000) continue;

		bool ex = (entry[0] == 't') || (entry[0] == 'r');
		char opt[32] = {};
		substrcpy(opt, entry + 1, 0);
		if (!opt[0]) continue;

		fprintf(stderr, "SQLite SRAM autosave candidate: opt=%s ex=%d label=%s score=%d\n", opt, ex ? 1 : 0, label, score);

		if (score <= best_score) continue;
		best_score = score;
		best_ex = ex;
		snprintf(best_opt, sizeof(best_opt), "%s", opt);
		snprintf(best_label, sizeof(best_label), "%s", label);
	}

	if (best_score <= -1000) return false;

	snprintf(opt_out, opt_size, "%s", best_opt);
	*ex_out = best_ex;
	snprintf(label_out, label_size, "%s", best_label);
	return true;
}

static void sqlite_sram_poll_export_trigger()
{
	if (!sqlite_sram_any_slot_enabled())
	{
		g_autosave.timer = 0;
		return;
	}

	if (!g_autosave.scanned)
	{
		g_autosave.scanned = true;
		user_io_read_confstr();
		g_autosave.found = sqlite_sram_find_export_trigger(g_autosave.opt, sizeof(g_autosave.opt), &g_autosave.ex, g_autosave.label, sizeof(g_autosave.label));
		if (g_autosave.found)
		{
			fprintf(stderr, "SQLite SRAM autosave trigger found: opt=%s ex=%d label=%s\n", g_autosave.opt, g_autosave.ex ? 1 : 0, g_autosave.label);
		}
		else
		{
			fprintf(stderr, "SQLite SRAM autosave trigger not found in core config string.\n");
		}
	}

	if (!g_autosave.found) return;

	if (!g_autosave.timer)
	{
		g_autosave.timer = GetTimer(sqlite_sram_interval_ms());
		return;
	}

	if (!CheckTimer(g_autosave.timer)) return;

	g_autosave.timer = GetTimer(sqlite_sram_interval_ms());
	user_io_status_set(g_autosave.opt, 1, g_autosave.ex);
	user_io_status_set(g_autosave.opt, 0, g_autosave.ex);
	fprintf(stderr, "SQLite SRAM autosave trigger fired: opt=%s label=%s\n", g_autosave.opt, g_autosave.label);
}

// Background writer.
//
// Commits take long enough on the SD card to make CD based cores skip, so they run
// on their own thread. One producer (main thread) and one consumer (the writer), so a
// ring with atomic counters is enough: queueing a save never waits for the writer.
//
//   g_job_head  jobs queued     written by main
//   g_job_done  jobs finished   written by the writer
//   g_job_reap  results taken   main only
//
// The writer owns entries [done, head), main owns all others.
#define SQLITE_SRAM_JOBS      8
#define SQLITE_SRAM_DRAIN_MS  20000

struct sqlite_sram_job_t
{
	uint8_t slot = 0;
	bool ok = false;
	char db_path[2080] = {};
	char full_db_path[2100] = {};
	std::vector<uint8_t> data;
};

static sqlite_sram_job_t g_jobs[SQLITE_SRAM_JOBS];
static std::atomic<uint32_t> g_job_head(0);
static std::atomic<uint32_t> g_job_done(0);
static uint32_t g_job_reap = 0;
static sem_t g_job_sem;
static bool g_writer_started = false;
static bool g_writer_failed = false;

static void sqlite_sram_run_job(sqlite_sram_job_t &job)
{
	sqlite3 *db = nullptr;
	bool unchanged = false;

	job.ok = sqlite_sram_open_db_full(job.full_db_path, &db);
	if (job.ok)
	{
		job.ok = sqlite_sram_latest_matches(db, job.data, &unchanged);
		if (job.ok && !unchanged) job.ok = sqlite_sram_insert(db, job.data);
		sqlite3_close(db);
	}

	fprintf(stderr, "SQLite SRAM %s: %s (%d bytes)\n", !job.ok ? "save failed" : unchanged ? "unchanged" : "saved",
		job.db_path, (int)job.data.size());
}

static void *sqlite_sram_writer(void *)
{
	setpriority(PRIO_PROCESS, syscall(SYS_gettid), 10);

	while (true)
	{
		while (sem_wait(&g_job_sem) < 0) {}

		const uint32_t done = g_job_done.load(std::memory_order_relaxed);
		if (done == g_job_head.load(std::memory_order_acquire)) continue;

		sqlite_sram_run_job(g_jobs[done % SQLITE_SRAM_JOBS]);
		g_job_done.store(done + 1, std::memory_order_release);
	}
	return nullptr;
}

static bool sqlite_sram_start_writer()
{
	if (g_writer_started) return true;
	if (g_writer_failed) return false;

	// Core #0: main spins on core #1.
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(0, &set);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setaffinity_np(&attr, sizeof(set), &set);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

	// Leave signals to the main thread.
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);

	pthread_t thread;
	g_writer_started = !sem_init(&g_job_sem, 0, 0) && !pthread_create(&thread, &attr, sqlite_sram_writer, nullptr);
	pthread_sigmask(SIG_SETMASK, &old, nullptr);
	pthread_attr_destroy(&attr);

	if (!g_writer_started)
	{
		g_writer_failed = true;
		fprintf(stderr, "SQLite SRAM warning: can't start the writer thread, saving on the main thread.\n");
	}
	return g_writer_started;
}

static bool sqlite_sram_jobs_pending()
{
	return g_job_done.load(std::memory_order_acquire) != g_job_head.load(std::memory_order_relaxed);
}

// Take the results of finished jobs. A failed save becomes dirty again and is retried.
static void sqlite_sram_reap()
{
	const uint32_t done = g_job_done.load(std::memory_order_acquire);
	for (; g_job_reap != done; g_job_reap++)
	{
		sqlite_sram_job_t &job = g_jobs[g_job_reap % SQLITE_SRAM_JOBS];
		std::vector<uint8_t>().swap(job.data);
		if (job.ok) continue;

		sqlite_sram_slot_t &state = g_slots[job.slot];
		if (!state.enabled || strcmp(state.db_path, job.db_path)) continue; // another save is mounted by now
		state.dirty = true;
		state.flush_timer = GetTimer(SQLITE_SRAM_RETRY_MS);
		state.force_timer = 0;
	}
}

// Wait for all queued saves. Needed wherever main uses a DB itself or is about to exit.
static bool sqlite_sram_drain()
{
	if (sqlite_sram_jobs_pending())
	{
		const unsigned long timeout = GetTimer(SQLITE_SRAM_DRAIN_MS);
		while (sqlite_sram_jobs_pending())
		{
			if (CheckTimer(timeout))
			{
				fprintf(stderr, "SQLite SRAM warning: timeout waiting for the writer.\n");
				sqlite_sram_reap();
				return false;
			}
			usleep(1000);
		}
	}
	sqlite_sram_reap();
	return true;
}

// Queue the slot's save if it is dirty, without waiting.
static void sqlite_sram_queue_flush(uint8_t slot)
{
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return;

	sqlite_sram_slot_t &state = g_slots[slot];
	if (!state.enabled || !state.dirty || !state.img) return;

	sqlite_sram_reap();

	const uint32_t head = g_job_head.load(std::memory_order_relaxed);
	if (head - g_job_reap >= SQLITE_SRAM_JOBS)
	{
		// Writer is behind. Stay dirty, try again soon with what is current by then.
		state.flush_timer = GetTimer(SQLITE_SRAM_QUIET_MS);
		state.force_timer = 0;
		return;
	}

	sqlite_sram_job_t &job = g_jobs[head % SQLITE_SRAM_JOBS];
	if (!sqlite_sram_read_image(state.img, job.data))
	{
		state.flush_timer = GetTimer(SQLITE_SRAM_RETRY_MS);
		state.force_timer = 0;
		return;
	}

	job.slot = slot;
	job.ok = false;
	snprintf(job.db_path, sizeof(job.db_path), "%s", state.db_path);
	snprintf(job.full_db_path, sizeof(job.full_db_path), "%s", getFullPath(state.db_path));

	state.dirty = false;
	state.flush_timer = 0;
	state.force_timer = 0;

	const bool threaded = sqlite_sram_start_writer();
	if (!threaded) sqlite_sram_run_job(job);
	g_job_head.store(head + 1, std::memory_order_release);
	if (threaded) sem_post(&g_job_sem);
	else g_job_done.store(head + 1, std::memory_order_release);
}

// Queue the slot's save if it is dirty and wait until everything is stored.
static bool sqlite_sram_flush_sync(uint8_t slot)
{
	// make sure there is room, so the save can't be left out
	if (slot < SQLITE_SRAM_MAX_SLOTS && g_slots[slot].dirty && !sqlite_sram_drain()) return false;
	sqlite_sram_queue_flush(slot);
	return sqlite_sram_drain();
}

static void sqlite_sram_poll_flush()
{
	for (uint8_t i = 0; i < SQLITE_SRAM_MAX_SLOTS; i++)
	{
		sqlite_sram_slot_t &state = g_slots[i];
		if (!state.enabled || !state.dirty || !state.flush_timer) continue;
		if (!CheckTimer(state.flush_timer) && !(state.force_timer && CheckTimer(state.force_timer))) continue;
		sqlite_sram_queue_flush(i);
	}
}

static bool sqlite_sram_ui_slot_usable(int slot)
{
	return slot >= 0 && slot < SQLITE_SRAM_MAX_SLOTS && g_slots[slot].enabled && g_slots[slot].db_path[0];
}

static int sqlite_sram_find_ui_slot()
{
	if (sqlite_sram_ui_slot_usable(g_ui_slot)) return g_ui_slot;

	for (int i = 0; i < SQLITE_SRAM_MAX_SLOTS; i++)
	{
		if (sqlite_sram_ui_slot_usable(i)) return i;
	}
	return -1;
}

#endif

int sqlite_sram_runtime_enabled()
{
#if SQLITE_SRAM_SNAPSHOTS
	return cfg.sqlite_sram_enable ? 1 : 0;
#else
	return 0;
#endif
}

void sqlite_sram_reset()
{
#if SQLITE_SRAM_SNAPSHOTS
	memset(g_slots, 0, sizeof(g_slots));
	memset(&g_autosave, 0, sizeof(g_autosave));
	g_ui_slot = -1;
#endif
}

bool sqlite_sram_mount_virtual(uint8_t slot, const char *save_path, int pre_size, fileTYPE *img)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return false;
	if (slot >= SQLITE_SRAM_MAX_SLOTS || !save_path || !save_path[0] || !img) return false;

	// The same save may still be on its way to the DB.
	sqlite_sram_drain();
	sqlite_sram_configure_slot(slot, img, save_path);

	char tmp_path[64] = {};
	snprintf(tmp_path, sizeof(tmp_path), "/tmp/mister_sram_slot_%u.bin", slot);

	if (!FileOpenEx(img, tmp_path, O_CREAT | O_RDWR | O_TRUNC | O_SYNC, 1, 0))
	{
		fprintf(stderr, "SQLite SRAM error: failed to create temporary save image \"%s\".\n", tmp_path);
		sqlite_sram_configure_slot(slot, img, nullptr);
		return false;
	}
	snprintf(img->path, sizeof(img->path), "%s", tmp_path);

	if (!sqlite_sram_run_db_migrations(g_slots[slot].db_path))
	{
		fprintf(stderr, "SQLite SRAM warning: DB migration check failed for \"%s\".\n", save_path);
	}

	if (!sqlite_sram_import_save_file(save_path, g_slots[slot].db_path))
	{
		fprintf(stderr, "SQLite SRAM warning: save file import failed for \"%s\".\n", save_path);
	}

	// An explicitly queued save goes last, so it wins.
	if (!sqlite_sram_import_queued_save(save_path, g_slots[slot].db_path))
	{
		fprintf(stderr, "SQLite SRAM warning: queued save import failed for \"%s\".\n", save_path);
	}

	std::vector<uint8_t> latest;
	bool found = false;
	if (!sqlite_sram_load_latest(g_slots[slot].db_path, pre_size, latest, &found))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to load latest snapshot for \"%s\".\n", save_path);
	}

	const bool have_snapshot = found && !latest.empty();
	if (have_snapshot)
	{
		if (!sqlite_sram_write_image(img, latest.data(), latest.size()))
		{
			fprintf(stderr, "SQLite SRAM error: failed to restore snapshot for \"%s\".\n", save_path);
			FileClose(img);
			sqlite_sram_configure_slot(slot, img, nullptr);
			return false;
		}

		if (pre_size > (int)latest.size())
		{
			if (!FileSeek(img, latest.size(), SEEK_SET))
			{
				FileClose(img);
				sqlite_sram_configure_slot(slot, img, nullptr);
				return false;
			}

			static uint8_t ff_buf[4096] = {};
			static bool ff_init = false;
			if (!ff_init)
			{
				memset(ff_buf, 0xFF, sizeof(ff_buf));
				ff_init = true;
			}

			int remaining = pre_size - (int)latest.size();
			while (remaining > 0)
			{
				int chunk = (remaining > (int)sizeof(ff_buf)) ? (int)sizeof(ff_buf) : remaining;
				if (FileWriteAdv(img, ff_buf, chunk, -1) != chunk)
				{
					FileClose(img);
					sqlite_sram_configure_slot(slot, img, nullptr);
					return false;
				}
				remaining -= chunk;
			}

			FileSeek(img, 0, SEEK_SET);
		}

		fprintf(stderr, "SQLite SRAM loaded: %s (%d bytes)\n", save_path, (int)latest.size());
	}
	else if (pre_size > 0)
	{
		if (!sqlite_sram_fill_ff(img, pre_size))
		{
			FileClose(img);
			sqlite_sram_configure_slot(slot, img, nullptr);
			return false;
		}
	}
	else
	{
		img->type = 2;
	}

	return true;
#else
	(void)slot;
	(void)save_path;
	(void)pre_size;
	(void)img;
	return false;
#endif
}

void sqlite_sram_unmount_slot(uint8_t slot)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return;
	sqlite_sram_configure_slot(slot, nullptr, nullptr);
#else
	(void)slot;
#endif
}

void sqlite_sram_mark_save_dirty(uint8_t slot)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return;
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return;

	sqlite_sram_slot_t &state = g_slots[slot];
	if (!state.enabled) return;

	// Saves arrive as many small writes: wait for them to stop instead of
	// storing every intermediate state.
	if (!state.dirty) state.force_timer = GetTimer(SQLITE_SRAM_MAX_DEFER_MS);
	state.dirty = true;
	state.flush_timer = GetTimer(SQLITE_SRAM_QUIET_MS);
#else
	(void)slot;
#endif
}

void sqlite_sram_flush_slot(uint8_t slot)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return;
	if (slot >= SQLITE_SRAM_MAX_SLOTS) return;
	sqlite_sram_queue_flush(slot);
#else
	(void)slot;
#endif
}

void sqlite_sram_flush_slot_sync(uint8_t slot)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return;
	if (slot >= SQLITE_SRAM_MAX_SLOTS || !g_slots[slot].enabled) return;
	sqlite_sram_flush_sync(slot);
#else
	(void)slot;
#endif
}

bool sqlite_sram_busy()
{
#if SQLITE_SRAM_SNAPSHOTS
	return sqlite_sram_jobs_pending();
#else
	return false;
#endif
}

void sqlite_sram_flush_all()
{
#if SQLITE_SRAM_SNAPSHOTS
	for (int i = 0; i < SQLITE_SRAM_MAX_SLOTS; i++)
	{
		if (g_slots[i].enabled && g_slots[i].dirty) sqlite_sram_flush_sync(i);
	}
	sqlite_sram_drain();
#endif
}

bool sqlite_sram_has_save(const char *save_path)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled() || !save_path || !save_path[0]) return false;

	sqlite_sram_drain();

	char db_path[2080] = {};
	snprintf(db_path, sizeof(db_path), "%s.sqlite3", save_path);

	std::vector<uint8_t> latest;
	bool found = false;
	return sqlite_sram_load_latest(db_path, 0, latest, &found) && found && !latest.empty();
#else
	(void)save_path;
	return false;
#endif
}

void sqlite_sram_poll()
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return;
	sqlite_sram_reap();
	sqlite_sram_poll_export_trigger();
	sqlite_sram_poll_flush();
#endif
}

bool sqlite_sram_ui_available()
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return false;
	return sqlite_sram_find_ui_slot() >= 0;
#else
	return false;
#endif
}

int sqlite_sram_ui_count()
{
	int count = 0;
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return 0;
	for (int i = 0; i < SQLITE_SRAM_MAX_SLOTS; i++) count += sqlite_sram_ui_slot_usable(i);
#endif
	return count;
}

void sqlite_sram_ui_next()
{
#if SQLITE_SRAM_SNAPSHOTS
	const int cur = sqlite_sram_find_ui_slot();
	if (cur < 0) return;
	for (int i = 1; i <= SQLITE_SRAM_MAX_SLOTS; i++)
	{
		const int slot = (cur + i) % SQLITE_SRAM_MAX_SLOTS;
		if (!sqlite_sram_ui_slot_usable(slot)) continue;
		g_ui_slot = slot;
		return;
	}
#endif
}

void sqlite_sram_ui_label(char *out, size_t out_size)
{
	if (!out || !out_size) return;
	out[0] = 0;
#if SQLITE_SRAM_SNAPSHOTS
	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return;

	const char *path = g_slots[slot].save_path;
	const char *name = strrchr(path, '/');
	name = name ? name + 1 : path;

	if (is_n64())
	{
		const char *ext = strrchr(name, '.');
		if (ext && !strcasecmp(ext, ".cpk"))
		{
			// "<game>_<controller>.cpk"
			const char *num = strrchr(name, '_');
			snprintf(out, out_size, "Controller Pak %d", num ? atoi(num + 1) : slot);
			return;
		}
		// The Transfer Pak uses the Game Boy game's own .sav, if one is loaded.
		if (ext && (!strcasecmp(ext, ".tpk") || !strcasecmp(ext, ".sav")))
		{
			snprintf(out, out_size, "Transfer Pak");
			return;
		}
		snprintf(out, out_size, "Cartridge");
		return;
	}

	snprintf(out, out_size, "%s", name);
#endif
}

bool sqlite_sram_tag_latest(const char *tag)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled() || !tag || !tag[0]) return false;

	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return false;

	sqlite_sram_flush_sync((uint8_t)slot);

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(g_slots[slot].db_path, &db)) return false;
	if (!sqlite_sram_exec(db, "BEGIN IMMEDIATE;"))
	{
		sqlite3_close(db);
		return false;
	}

	bool ok = false;
	sqlite3_stmt *stmt = nullptr;
	bool have_crc32 = false;
	if (!sqlite_sram_column_exists(db, "snapshots", "crc32", &have_crc32))
	{
		sqlite_sram_exec(db, "ROLLBACK;");
		sqlite3_close(db);
		return false;
	}

	const char *tag_sql = have_crc32
		? "INSERT INTO snapshots(ts_ms, crc32, sram, tag) SELECT ?, crc32, sram, ? FROM snapshots ORDER BY id DESC LIMIT 1;"
		: "INSERT INTO snapshots(ts_ms, sram, tag) SELECT ?, sram, ? FROM snapshots ORDER BY id DESC LIMIT 1;";
	if (sqlite3_prepare_v2(db, tag_sql, -1, &stmt, 0) == SQLITE_OK)
	{
		sqlite3_bind_int64(stmt, 1, sqlite_sram_timestamp_ms());
		sqlite3_bind_text(stmt, 2, tag, -1, SQLITE_TRANSIENT);
		ok = (sqlite3_step(stmt) == SQLITE_DONE) && (sqlite3_changes(db) > 0);
		sqlite3_finalize(stmt);
	}

	if (ok) ok = sqlite_sram_exec(db, "COMMIT;");
	if (!ok) sqlite_sram_exec(db, "ROLLBACK;");

	sqlite3_close(db);
	return ok;
#else
	(void)tag;
	return false;
#endif
}

int sqlite_sram_list_tagged(sram_store_tagged_snapshot_t *out, int max_items)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled() || !out || max_items <= 0) return 0;

	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return 0;

	sqlite_sram_drain();

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(g_slots[slot].db_path, &db)) return 0;

	int count = 0;
	sqlite3_stmt *stmt = nullptr;

	bool have_tombstones = false;
	if (!sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check tombstone table for tagged list, proceeding without tombstone filter.\n");
		have_tombstones = false;
	}

	const char *list_sql = have_tombstones
		? "SELECT id, ts_ms, tag FROM snapshots s WHERE tag IS NOT NULL AND tag <> '' AND NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) ORDER BY id DESC LIMIT ?1;"
		: "SELECT id, ts_ms, tag FROM snapshots WHERE tag IS NOT NULL AND tag <> '' ORDER BY id DESC LIMIT ?1;";
	if (sqlite3_prepare_v2(db, list_sql, -1, &stmt, 0) == SQLITE_OK)
	{
		sqlite3_bind_int(stmt, 1, max_items);
		while (count < max_items)
		{
			const int rc = sqlite3_step(stmt);
			if (rc == SQLITE_DONE) break;
			if (rc != SQLITE_ROW) break;

			out[count].id = sqlite3_column_int64(stmt, 0);
			out[count].ts_ms = sqlite3_column_int64(stmt, 1);
			const unsigned char *tag = sqlite3_column_text(stmt, 2);
			if (tag) snprintf(out[count].tag, sizeof(out[count].tag), "%s", (const char*)tag);
			else out[count].tag[0] = 0;
			count++;
		}
		sqlite3_finalize(stmt);
	}

	sqlite3_close(db);
	return count;
#else
	(void)out;
	(void)max_items;
	return 0;
#endif
}

bool sqlite_sram_restore_tagged(int64_t snapshot_id)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return false;

	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return false;

	// Keep the current save in the history, and below the restored one.
	if (!sqlite_sram_flush_sync((uint8_t)slot)) return false;

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(g_slots[slot].db_path, &db)) return false;
	if (!sqlite_sram_exec(db, "BEGIN IMMEDIATE;"))
	{
		sqlite3_close(db);
		return false;
	}

	bool ok = false;
	sqlite3_stmt *stmt = nullptr;
	bool have_crc32 = false;
	if (!sqlite_sram_column_exists(db, "snapshots", "crc32", &have_crc32))
	{
		sqlite_sram_exec(db, "ROLLBACK;");
		sqlite3_close(db);
		return false;
	}

	bool have_tombstones = false;
	if (!sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: failed to check tombstone table for tagged restore, proceeding without tombstone filter.\n");
		have_tombstones = false;
	}

	const char *restore_sql = nullptr;
	if (have_crc32)
	{
		restore_sql = have_tombstones
			? "INSERT INTO snapshots(ts_ms, crc32, sram, tag) SELECT ?1, crc32, sram, NULL FROM snapshots s WHERE id = ?2 AND tag IS NOT NULL AND NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) LIMIT 1;"
			: "INSERT INTO snapshots(ts_ms, crc32, sram, tag) SELECT ?1, crc32, sram, NULL FROM snapshots WHERE id = ?2 AND tag IS NOT NULL LIMIT 1;";
	}
	else
	{
		restore_sql = have_tombstones
			? "INSERT INTO snapshots(ts_ms, sram, tag) SELECT ?1, sram, NULL FROM snapshots s WHERE id = ?2 AND tag IS NOT NULL AND NOT EXISTS (SELECT 1 FROM snapshot_tombstones t WHERE t.snapshot_id = s.id) LIMIT 1;"
			: "INSERT INTO snapshots(ts_ms, sram, tag) SELECT ?1, sram, NULL FROM snapshots WHERE id = ?2 AND tag IS NOT NULL LIMIT 1;";
	}
	if (sqlite3_prepare_v2(db, restore_sql, -1, &stmt, 0) == SQLITE_OK)
	{
		sqlite3_bind_int64(stmt, 1, sqlite_sram_timestamp_ms());
		sqlite3_bind_int64(stmt, 2, snapshot_id);
		ok = (sqlite3_step(stmt) == SQLITE_DONE) && (sqlite3_changes(db) > 0);
		sqlite3_finalize(stmt);
	}

	if (ok) ok = sqlite_sram_exec(db, "COMMIT;");
	if (!ok) sqlite_sram_exec(db, "ROLLBACK;");

	// The caller reboots: nothing pending may land on top of the restored save.
	if (ok) g_slots[slot].dirty = false;

	sqlite3_close(db);
	return ok;
#else
	(void)snapshot_id;
	return false;
#endif
}

bool sqlite_sram_delete_tagged(int64_t snapshot_id)
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return false;

	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return false;

	sqlite_sram_drain();

	sqlite3 *db = nullptr;
	if (!sqlite_sram_open_db(g_slots[slot].db_path, &db)) return false;
	if (!sqlite_sram_exec(db, "BEGIN IMMEDIATE;"))
	{
		sqlite3_close(db);
		return false;
	}

	bool ok = false;
	sqlite3_stmt *stmt = nullptr;

	bool have_tombstones = false;
	if (!sqlite_sram_table_exists(db, "snapshot_tombstones", &have_tombstones))
	{
		fprintf(stderr, "SQLite SRAM warning: tombstone table missing; cannot delete tagged snapshot yet.\n");
		have_tombstones = false;
	}

	if (have_tombstones && sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO snapshot_tombstones(snapshot_id, ts_ms) SELECT id, ?1 FROM snapshots WHERE id = ?2 AND tag IS NOT NULL LIMIT 1;", -1, &stmt, 0) == SQLITE_OK)
	{
		sqlite3_bind_int64(stmt, 1, sqlite_sram_timestamp_ms());
		sqlite3_bind_int64(stmt, 2, snapshot_id);
		ok = (sqlite3_step(stmt) == SQLITE_DONE);
		sqlite3_finalize(stmt);
	}

	if (ok)
	{
		stmt = nullptr;
		bool exists = false;
		if (sqlite3_prepare_v2(db, "SELECT 1 FROM snapshot_tombstones WHERE snapshot_id = ?1 LIMIT 1;", -1, &stmt, 0) == SQLITE_OK)
		{
			sqlite3_bind_int64(stmt, 1, snapshot_id);
			exists = (sqlite3_step(stmt) == SQLITE_ROW);
			sqlite3_finalize(stmt);
		}
		ok = exists;
	}

	if (ok) ok = sqlite_sram_exec(db, "COMMIT;");
	if (!ok) sqlite_sram_exec(db, "ROLLBACK;");

	sqlite3_close(db);
	return ok;
#else
	(void)snapshot_id;
	return false;
#endif
}

bool sqlite_sram_export_latest()
{
#if SQLITE_SRAM_SNAPSHOTS
	if (!sqlite_sram_runtime_enabled()) return false;
	const int slot = sqlite_sram_find_ui_slot();
	if (slot < 0) return false;
	sqlite_sram_flush_sync((uint8_t)slot);
	return sqlite_sram_export_latest_slot((uint8_t)slot);
#else
	return false;
#endif
}

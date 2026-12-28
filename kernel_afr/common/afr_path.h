#ifndef AFR_PATH_H
#define AFR_PATH_H

#include <stddef.h>
#include <stdint.h>

#define AFR_SLOT_COUNT      32
#define AFR_SLOT_SIZE       512
#define AFR_SLOTS_PAGE_SIZE (AFR_SLOT_COUNT * AFR_SLOT_SIZE)

/*
 * Returns 1 iff tid is a valid 9-character game Title ID:
 * prefix "CUSA" or "PPSA" followed by exactly 5 ASCII digits and NUL.
 */
int afr_is_game_tid(const char *tid);

/*
 * Normalizes a path rooted at "/app0/" or "app0/" (after skipping optional
 * leading "./" segments):
 *  - Extracts the relative path after "app0/".
 *  - Converts '\\' to '/' and collapses consecutive '/'.
 *  - Skips standalone "." components.
 *  - Rejects any ".." path component (strict Path Traversal protection),
 *    empty relative paths, non-app0 prefixes, or outputs exceeding out_cap.
 *
 * Returns 1 on success (with NUL-terminated out_rel), 0 on rejection
 * (setting out_rel[0] = '\0' when out_rel != NULL and out_cap > 0).
 */
int afr_normalize_app0_path(const char *in_path, char *out_rel, size_t out_cap);

/*
 * Lock-free atomic allocator for 32 independent per-thread slots
 * (32 x 512B = 16KB page).
 *
 * afr_slot_acquire returns slot index [0..31] on success, or -1 if full/NULL.
 * afr_slot_release frees slot index [0..31] atomically (no-op on invalid args).
 */
int afr_slot_acquire(volatile uint32_t *bitmap);
void afr_slot_release(volatile uint32_t *bitmap, int slot);

#endif /* AFR_PATH_H */

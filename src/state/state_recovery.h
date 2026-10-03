#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum vjlink_state_recovery_source {
	VJLINK_STATE_RECOVERY_NONE = 0,
	VJLINK_STATE_RECOVERY_PRIMARY,
	VJLINK_STATE_RECOVERY_BACKUP,
	VJLINK_STATE_RECOVERY_TEMPORARY,
};

typedef char *(*vjlink_state_read_fn)(const char *path, void *opaque);
typedef void (*vjlink_state_release_fn)(char *text, void *opaque);
typedef bool (*vjlink_state_apply_fn)(const char *json, void *opaque);

/* Try the primary state, then the atomic-write backup and temp files.
 * A candidate is accepted only when apply_fn validates and applies it. */
enum vjlink_state_recovery_source vjlink_state_load_recoverable(
	const char *path, vjlink_state_read_fn read_fn,
	vjlink_state_release_fn release_fn, vjlink_state_apply_fn apply_fn,
	void *opaque);

#ifdef __cplusplus
}
#endif

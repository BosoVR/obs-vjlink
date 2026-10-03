#include "state_recovery.h"

#include <stdio.h>
#include <string.h>

enum vjlink_state_recovery_source vjlink_state_load_recoverable(
	const char *path, vjlink_state_read_fn read_fn,
	vjlink_state_release_fn release_fn, vjlink_state_apply_fn apply_fn,
	void *opaque)
{
	char candidates[3][1100];
	enum vjlink_state_recovery_source sources[3] = {
		VJLINK_STATE_RECOVERY_PRIMARY,
		VJLINK_STATE_RECOVERY_BACKUP,
		VJLINK_STATE_RECOVERY_TEMPORARY,
	};

	if (!path || !*path || !read_fn || !release_fn || !apply_fn)
		return VJLINK_STATE_RECOVERY_NONE;

	if (snprintf(candidates[0], sizeof(candidates[0]), "%s", path) >=
	    (int)sizeof(candidates[0]) ||
	    snprintf(candidates[1], sizeof(candidates[1]), "%s.bak", path) >=
	    (int)sizeof(candidates[1]) ||
	    snprintf(candidates[2], sizeof(candidates[2]), "%s.tmp", path) >=
	    (int)sizeof(candidates[2]))
		return VJLINK_STATE_RECOVERY_NONE;

	for (int i = 0; i < 3; i++) {
		char *json = read_fn(candidates[i], opaque);
		if (!json)
			continue;
		bool accepted = apply_fn(json, opaque);
		release_fn(json, opaque);
		if (accepted)
			return sources[i];
	}

	return VJLINK_STATE_RECOVERY_NONE;
}

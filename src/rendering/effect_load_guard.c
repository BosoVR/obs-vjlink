#include "effect_load_guard.h"

bool vjlink_effect_load_should_attempt(bool attempted,
				       time_t last_attempt_mtime,
				       bool current_mtime_valid,
				       time_t current_mtime)
{
	if (!attempted)
		return true;

	return current_mtime_valid && current_mtime > last_attempt_mtime;
}

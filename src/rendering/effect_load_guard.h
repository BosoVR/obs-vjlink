#pragma once

#include <stdbool.h>
#include <time.h>

bool vjlink_effect_load_should_attempt(bool attempted,
				       time_t last_attempt_mtime,
				       bool current_mtime_valid,
				       time_t current_mtime);

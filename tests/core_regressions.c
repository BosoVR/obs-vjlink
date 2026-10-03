#include "state/state_recovery.h"
#include "audio/manual_bpm_mailbox.h"
#include "controls/pending_param_queue.h"
#include "rendering/effect_load_guard.h"
#include "rendering/strobe_limiter.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition, message)                                                \
	do {                                                                      \
		if (!(condition)) {                                                \
			fprintf(stderr, "FAIL: %s\n", message);                    \
			return false;                                             \
		}                                                                 \
	} while (0)

struct fake_state_files {
	const char *primary;
	const char *backup;
	const char *temporary;
	int reads;
};

static char *fake_read(const char *path, void *opaque)
{
	struct fake_state_files *files = opaque;
	const char *value = NULL;
	files->reads++;
	if (strstr(path, ".bak"))
		value = files->backup;
	else if (strstr(path, ".tmp"))
		value = files->temporary;
	else
		value = files->primary;
	if (!value)
		return NULL;
	size_t len = strlen(value) + 1;
	char *copy = malloc(len);
	if (copy)
		memcpy(copy, value, len);
	return copy;
}

static void fake_release(char *text, void *opaque)
{
	(void)opaque;
	free(text);
}

static bool fake_apply(const char *json, void *opaque)
{
	(void)opaque;
	return strcmp(json, "valid") == 0;
}

static bool test_state_recovers_backup_after_interrupted_rotation(void)
{
	struct fake_state_files files = {NULL, "valid", "stale", 0};
	enum vjlink_state_recovery_source source =
		vjlink_state_load_recoverable("state.json", fake_read,
					      fake_release, fake_apply, &files);
	CHECK(source == VJLINK_STATE_RECOVERY_BACKUP,
	      "missing primary must recover the last valid .bak state");
	CHECK(files.reads == 2, "loader must stop after accepting the backup");

	files.primary = "corrupt";
	files.backup = "valid";
	files.temporary = NULL;
	files.reads = 0;
	source = vjlink_state_load_recoverable("state.json", fake_read,
					     fake_release, fake_apply, &files);
	CHECK(source == VJLINK_STATE_RECOVERY_BACKUP,
	      "corrupt primary must fall back to a valid .bak state");
	return true;
}

static bool test_manual_bpm_mailbox_crosses_threads_once(void)
{
	struct vjlink_manual_bpm_mailbox mailbox;
	float bpm = 0.0f;
	vjlink_manual_bpm_mailbox_init(&mailbox);
	vjlink_manual_bpm_publish(&mailbox, 137.25f);
	CHECK(vjlink_manual_bpm_consume(&mailbox, &bpm),
	      "published BPM must be consumable by the audio thread");
	CHECK(fabsf(bpm - 137.25f) < 0.01f, "mailbox must preserve BPM value");
	CHECK(!vjlink_manual_bpm_consume(&mailbox, &bpm),
	      "a manual BPM request must be consumed only once");
	return true;
}

static bool test_pending_param_preserves_chain_slot(void)
{
	struct vjlink_pending_param queue[2];
	struct vjlink_pending_param drained[2];
	int count = 0;
	CHECK(vjlink_pending_param_push(queue, &count, 2, 3, "speed", 1.75f),
	      "queue must accept a valid parameter command");
	CHECK(count == 1 && queue[0].chain_index == 3,
	      "queue must preserve the requested chain index");
	CHECK(vjlink_pending_param_drain(queue, &count, 2, drained, 2) == 1,
	      "queue must drain the queued command");
	CHECK(drained[0].chain_index == 3 && strcmp(drained[0].name, "speed") == 0,
	      "drained command must target the original chain slot");
	CHECK(count == 0, "drain must empty the queue");
	return true;
}

static bool test_strobe_limit_clamps_existing_rate(void)
{
	float requested = 0.0f;
	float effective = 0.0f;
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "flash_rate", 16.0f) - 8.0f) < 0.001f,
	      "enabling an 8 Hz limit must clamp an existing 16 Hz flash rate");
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "strobe_rate", 6.0f) - 6.0f) < 0.001f,
	      "rates already below the limit must remain unchanged");
	CHECK(fabsf(vjlink_strobe_limit_value(8.0f, "speed", 16.0f) - 16.0f) < 0.001f,
	      "non-strobe parameters must remain unchanged");

	vjlink_strobe_store_requested(0.0f, "flash_rate", 30.0f,
				      &requested, &effective);
	vjlink_strobe_reapply_requested(12.0f, "flash_rate", requested,
					&effective);
	CHECK(fabsf(effective - 12.0f) < 0.001f,
	      "enabling the limiter must clamp the effective rate");
	vjlink_strobe_reapply_requested(0.0f, "flash_rate", requested,
					&effective);
	CHECK(fabsf(effective - 30.0f) < 0.001f,
	      "disabling the limiter must restore the requested full rate");
	return true;
}

static bool test_failed_effect_load_waits_for_source_change(void)
{
	CHECK(vjlink_effect_load_should_attempt(false, 0, true, 100),
	      "an effect must receive one initial compile attempt");
	CHECK(!vjlink_effect_load_should_attempt(true, 100, true, 100),
	      "a failed effect must not be recompiled every frame");
	CHECK(vjlink_effect_load_should_attempt(true, 100, true, 101),
	      "a failed effect must retry after its shader file changes");
	return true;
}

int main(void)
{
	if (!test_state_recovers_backup_after_interrupted_rotation() ||
	    !test_manual_bpm_mailbox_crosses_threads_once() ||
	    !test_pending_param_preserves_chain_slot() ||
	    !test_strobe_limit_clamps_existing_rate() ||
	    !test_failed_effect_load_waits_for_source_change())
		return 1;
	puts("All core regression tests passed.");
	return 0;
}

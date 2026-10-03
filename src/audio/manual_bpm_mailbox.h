#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Single-value mailbox: the control thread publishes the newest tap and
 * the audio thread consumes it exactly once. No detector pointer crosses
 * thread or lifetime boundaries. */
struct vjlink_manual_bpm_mailbox {
	volatile long bpm_milli;
};

void vjlink_manual_bpm_mailbox_init(struct vjlink_manual_bpm_mailbox *mailbox);
void vjlink_manual_bpm_publish(struct vjlink_manual_bpm_mailbox *mailbox,
			       float bpm);
bool vjlink_manual_bpm_consume(struct vjlink_manual_bpm_mailbox *mailbox,
			       float *bpm_out);

#ifdef __cplusplus
}
#endif

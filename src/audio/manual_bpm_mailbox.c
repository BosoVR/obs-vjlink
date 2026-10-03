#include "manual_bpm_mailbox.h"

#ifdef _WIN32
#include <windows.h>
static long atomic_exchange_long(volatile long *target, long value)
{
	return (long)InterlockedExchange((volatile LONG *)target, (LONG)value);
}
#else
static long atomic_exchange_long(volatile long *target, long value)
{
	return __atomic_exchange_n(target, value, __ATOMIC_ACQ_REL);
}
#endif

void vjlink_manual_bpm_mailbox_init(struct vjlink_manual_bpm_mailbox *mailbox)
{
	if (mailbox)
		atomic_exchange_long(&mailbox->bpm_milli, 0);
}

void vjlink_manual_bpm_publish(struct vjlink_manual_bpm_mailbox *mailbox,
			       float bpm)
{
	if (!mailbox || bpm <= 0.0f)
		return;
	if (bpm < 30.0f)
		bpm = 30.0f;
	if (bpm > 300.0f)
		bpm = 300.0f;
	long bpm_milli = (long)(bpm * 1000.0f + 0.5f);
	atomic_exchange_long(&mailbox->bpm_milli, bpm_milli);
}

bool vjlink_manual_bpm_consume(struct vjlink_manual_bpm_mailbox *mailbox,
			       float *bpm_out)
{
	if (!mailbox || !bpm_out)
		return false;
	long bpm_milli = atomic_exchange_long(&mailbox->bpm_milli, 0);
	if (bpm_milli <= 0)
		return false;
	*bpm_out = (float)bpm_milli / 1000.0f;
	return true;
}

#include "pending_param_queue.h"

#include <string.h>

bool vjlink_pending_param_push(struct vjlink_pending_param *queue, int *count,
			       int capacity, int chain_index,
			       const char *name, float value)
{
	if (!queue || !count || capacity <= 0 || !name || !*name ||
	    *count < 0 || *count >= capacity)
		return false;

	struct vjlink_pending_param *command = &queue[*count];
	strncpy(command->name, name, sizeof(command->name) - 1);
	command->name[sizeof(command->name) - 1] = '\0';
	command->value = value;
	command->chain_index = chain_index;
	(*count)++;
	return true;
}

size_t vjlink_pending_param_drain(struct vjlink_pending_param *queue, int *count,
				  int capacity,
				  struct vjlink_pending_param *destination,
				  size_t destination_capacity)
{
	if (!queue || !count || !destination || capacity <= 0 ||
	    *count <= 0 || destination_capacity == 0)
		return 0;

	int available = *count > capacity ? capacity : *count;
	size_t drained = (size_t)available;
	if (drained > destination_capacity)
		drained = destination_capacity;
	memcpy(destination, queue, drained * sizeof(*destination));

	int remaining = available - (int)drained;
	if (remaining > 0)
		memmove(queue, queue + drained,
			(size_t)remaining * sizeof(*queue));
	*count = remaining;
	return drained;
}

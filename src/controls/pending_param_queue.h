#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vjlink_pending_param {
	char name[64];
	float value;
	int chain_index;
};

bool vjlink_pending_param_push(struct vjlink_pending_param *queue, int *count,
			       int capacity, int chain_index,
			       const char *name, float value);
size_t vjlink_pending_param_drain(struct vjlink_pending_param *queue, int *count,
				  int capacity,
				  struct vjlink_pending_param *destination,
				  size_t destination_capacity);

#ifdef __cplusplus
}
#endif

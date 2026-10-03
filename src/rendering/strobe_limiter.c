#include "strobe_limiter.h"

#include <string.h>

float vjlink_strobe_limit_value(float limit_hz, const char *param_name,
				float value)
{
	if (limit_hz <= 0.0f || !param_name)
		return value;
	if ((strcmp(param_name, "flash_rate") == 0 ||
	     strcmp(param_name, "strobe_rate") == 0) && value > limit_hz)
		return limit_hz;
	return value;
}

void vjlink_strobe_store_requested(float limit_hz, const char *param_name,
				    float value, float *requested_out,
				    float *effective_out)
{
	if (requested_out)
		*requested_out = value;
	if (effective_out)
		*effective_out = vjlink_strobe_limit_value(limit_hz, param_name, value);
}

void vjlink_strobe_reapply_requested(float limit_hz, const char *param_name,
				      float requested,
				      float *effective_out)
{
	if (effective_out)
		*effective_out = vjlink_strobe_limit_value(
			limit_hz, param_name, requested);
}

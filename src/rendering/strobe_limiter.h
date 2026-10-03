#pragma once

#ifdef __cplusplus
extern "C" {
#endif

float vjlink_strobe_limit_value(float limit_hz, const char *param_name,
				float value);
void vjlink_strobe_store_requested(float limit_hz, const char *param_name,
				    float value, float *requested_out,
				    float *effective_out);
void vjlink_strobe_reapply_requested(float limit_hz, const char *param_name,
				      float requested,
				      float *effective_out);

#ifdef __cplusplus
}
#endif

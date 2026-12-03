#ifndef VJLINK_OBS_IMAGE_H
#define VJLINK_OBS_IMAGE_H

#include <obs-config.h>
#include <graphics/image-file.h>

/* OBS 33 replaced the image file API and changed the backing struct.
 * Use the SDK's type and entry points for the OBS build we target. */
#if LIBOBS_API_MAJOR_VER >= 33
typedef gs_image_file_ex_t vjlink_image_t;

static inline void vjlink_image_init(vjlink_image_t *image, const char *path)
{
	gs_image_file_ex_init(image, path, GS_IMAGE_ALPHA_STRAIGHT);
}

#define vjlink_image_free gs_image_file_ex_free
#define vjlink_image_init_texture gs_image_file_ex_init_texture
#define vjlink_image_tick gs_image_file_ex_tick
#define vjlink_image_update_texture gs_image_file_ex_update_texture
#else
typedef gs_image_file_t vjlink_image_t;

#define vjlink_image_init gs_image_file_init
#define vjlink_image_free gs_image_file_free
#define vjlink_image_init_texture gs_image_file_init_texture
#define vjlink_image_tick gs_image_file_tick
#define vjlink_image_update_texture gs_image_file_update_texture
#endif

#endif

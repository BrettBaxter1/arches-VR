#pragma once
#include "stdafx.hpp"

#define TRAX_USE_RT_CORE 1
#define TRAX_USE_HARDWARE_INTERSECTORS 0
#define TRAX_KERNEL_ARGS_ADDRESS 256ull

#define USE_HECWBVH_V1 0

namespace rtm {
#if USE_HECWBVH_V1
typedef rtm::HECWBVH CWBVH;
#else
typedef rtm::HE2CWBVH CWBVH;
#endif
}

struct TRaXKernelArgs
{
	uint32_t framebuffer_width;
	uint32_t framebuffer_height;
	uint32_t framebuffer_size;
	uint32_t* framebuffer;

	bool pregen_rays;

	rtm::Camera camera;
	rtm::vec3 light_dir;
	// One lens-distorted RGB ray per pixel, stored in consecutive stereo planes.
	rtm::Ray* rays;
	rtm::CWBVH::Node* nodes;
	rtm::FTB* ft_blocks;

	//mesh data
	rtm::uvec3* vertex_indices;
	rtm::uvec3* normal_indices;
	rtm::uvec3* tex_coord_indices;

	rtm::vec3* vertices;
	rtm::vec3* normals;
	rtm::vec2* tex_coords;

	uint* material_indices;
	rtm::Material* materials;

	// Stereo rendering arguments.
	uint32_t eye_width;
	uint32_t eye_height;
	uint32_t eye_count;
	rtm::Camera cameras[2];
	rtm::vec2 projection_offsets[2];

	// The renderer writes lens-distorted RGB samples. The second stage applies
	// chromatic correction and reconstructs foveation into this separate buffer.
	uint32_t* postprocess_framebuffer;
	// Lens calibration is applied to primary rays, before tracing the scene.
	rtm::vec2 lens_centers[2];
	float lens_k1;
	float lens_k2;
	// Per-channel radial scale factors for chromatic aberration correction.
	// Green is the neutral channel; red and blue can use slightly different
	// radial mappings because the lens refracts wavelengths differently.
	float lens_chromatic_scale[3];

	// Final display dimensions. eye_width/eye_height remain the render
	// dimensions when overscan is enabled; the host crops to these dimensions.
	uint32_t display_width;
	uint32_t display_height;

	// Fixed foveated sampling parameters. Rates of 1 disable foveation.
	rtm::vec2 foveation_center;
	float foveation_inner_radius;
	float foveation_outer_radius;
	uint32_t foveation_mid_rate;
	uint32_t foveation_outer_rate;

	bool multi_bounce;
	// Maximum number of secondary diffuse rays after the initial camera ray.
	uint32_t max_bounces;
	// Independent RGB diffuse paths per pixel, averaged before pixel encoding.
	uint32_t samples_per_pixel;
};

inline rtm::Ray generate_lens_ray(const TRaXKernelArgs& args, uint32_t eye,
	uint32_t x, uint32_t y)
{
	if(args.lens_k1 == 0.0f && args.lens_k2 == 0.0f)
		return args.cameras[eye].generate_ray_through_pixel(x, y, args.projection_offsets[eye], nullptr);
	const rtm::vec2 uv(((float)x + 0.5f) / (float)args.eye_width,
		((float)y + 0.5f) / (float)args.eye_height);
	const rtm::vec2 center = args.lens_centers[eye];
	const rtm::vec2 delta = (uv - center) * 2.0f;
	const float r2 = delta.x * delta.x + delta.y * delta.y;
	const float radial = 1.0f + args.lens_k1 * r2 + args.lens_k2 * r2 * r2;
	const rtm::vec2 source_uv = center + delta * (radial * 0.5f);
	return args.cameras[eye].generate_ray_through_uv(source_uv, args.projection_offsets[eye]);
}

inline uint32_t foveation_rate(const TRaXKernelArgs& args, uint32_t x, uint32_t y)
{
	const float u = ((float)x + 0.5f) / (float)args.eye_width;
	const float v = ((float)y + 0.5f) / (float)args.eye_height;
	const float dx = (u - args.foveation_center.x) * 2.0f;
	const float dy = (v - args.foveation_center.y) * 2.0f;
	const float radius_squared = dx * dx + dy * dy;
	const float inner_squared = args.foveation_inner_radius * args.foveation_inner_radius;
	const float outer_squared = args.foveation_outer_radius * args.foveation_outer_radius;

	if(radius_squared <= inner_squared)
		return 1u;
	if(radius_squared <= outer_squared)
		return args.foveation_mid_rate > 0u ? args.foveation_mid_rate : 1u;
	return args.foveation_outer_rate > 0u ? args.foveation_outer_rate : 1u;
}

inline bool foveation_should_trace(const TRaXKernelArgs& args, uint32_t x, uint32_t y)
{
	const uint32_t rate = foveation_rate(args, x, y);
	return rate == 1u || ((x % rate) == 0u && (y % rate) == 0u);
}

inline void foveation_source_pixel(const TRaXKernelArgs& args, uint32_t x, uint32_t y,
	uint32_t& source_x, uint32_t& source_y)
{
	source_x = x;
	source_y = y;
	if(args.foveation_mid_rate <= 1u && args.foveation_outer_rate <= 1u)
		return;
	// Snapping can cross into a coarser region. Keep snapping until the source
	// is a traced pixel there; coordinates only decrease, so this terminates.
	for(;;)
	{
		const uint32_t rate = foveation_rate(args, source_x, source_y);
		const uint32_t next_x = source_x - (source_x % rate);
		const uint32_t next_y = source_y - (source_y % rate);
		if(next_x == source_x && next_y == source_y)
			return;
		source_x = next_x;
		source_y = next_y;
	}
}

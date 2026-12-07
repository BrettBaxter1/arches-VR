#include "../trax-kernel/include.hpp"
#ifdef __riscv
#include "../trax-kernel/custom-instr.hpp"
#endif

inline uint32_t postprocess_source_pixel(const TRaXKernelArgs& args, uint32_t eye,
	uint32_t x, uint32_t y)
{
	uint32_t source_x;
	uint32_t source_y;
	foveation_source_pixel(args, x, y, source_x, source_y);
	return args.framebuffer[eye * args.eye_width * args.eye_height +
		source_y * args.eye_width + source_x];
}

// Invert the common lens mapping along the radius. If D is the destination's
// offset from the lens center, the renderer traced D * (1 + k1*r2 + k2*r4).
// A channel needs D * (1 + channel_scale*(k1*r2 + k2*r4)). Find t such that
// rendering at t*D produces that direction, without applying the lens twice.
inline float chromatic_source_scale(float k1_r2, float k2_r4, float channel_scale)
{
	const float target = 1.0f + channel_scale * (k1_r2 + k2_r4);
	float t = 1.0f;
	for(uint32_t iteration = 0; iteration < 4u; ++iteration)
	{
		const float t2 = t * t;
		const float a = k1_r2 * t2;
		const float b = k2_r4 * t2 * t2;
		const float derivative = 1.0f + 3.0f * a + 5.0f * b;
		if(rtm::abs(derivative) < 0.000001f)
			break;
		t -= (t * (1.0f + a + b) - target) / derivative;
	}
	return t;
}

inline uint32_t postprocess_channel(const TRaXKernelArgs& args, uint32_t eye,
	float x, float y, uint32_t channel)
{
	// Chromatic offsets can extend beyond the common RGB image even with no
	// overscan. Extend the edge texels instead of introducing black fringes or
	// reading another eye's image. This cannot recover unseen edge geometry.
	x = rtm::clamp(x, 0.0f, (float)(args.eye_width - 1u));
	y = rtm::clamp(y, 0.0f, (float)(args.eye_height - 1u));
	const uint32_t x0 = (uint32_t)x;
	const uint32_t y0 = (uint32_t)y;
	const uint32_t x1 = x0 + 1u < args.eye_width ? x0 + 1u : x0;
	const uint32_t y1 = y0 + 1u < args.eye_height ? y0 + 1u : y0;
	const float tx = x - (float)x0;
	const float ty = y - (float)y0;
	const uint32_t shift = channel * 8u;
	// Reconstruct every tap before filtering so skipped foveated pixels never
	// contribute their placeholder color, including at sampling-rate boundaries.
	const float c00 = (float)((postprocess_source_pixel(args, eye, x0, y0) >> shift) & 0xffu);
	const float c10 = (float)((postprocess_source_pixel(args, eye, x1, y0) >> shift) & 0xffu);
	const float c01 = (float)((postprocess_source_pixel(args, eye, x0, y1) >> shift) & 0xffu);
	const float c11 = (float)((postprocess_source_pixel(args, eye, x1, y1) >> shift) & 0xffu);
	const float c0 = c00 + (c10 - c00) * tx;
	const float c1 = c01 + (c11 - c01) * tx;
	return (uint32_t)(c0 + (c1 - c0) * ty + 0.5f);
}

inline uint32_t postprocess_pixel(const TRaXKernelArgs& args, uint32_t eye,
	uint32_t x, uint32_t y)
{
	const uint32_t base = postprocess_source_pixel(args, eye, x, y);
	if((args.lens_k1 == 0.0f && args.lens_k2 == 0.0f) ||
		(args.lens_chromatic_scale[0] == 1.0f &&
		 args.lens_chromatic_scale[1] == 1.0f &&
		 args.lens_chromatic_scale[2] == 1.0f))
		return base;

	const rtm::vec2 center = args.lens_centers[eye];
	const float dx = (((float)x + 0.5f) / (float)args.eye_width - center.x) * 2.0f;
	const float dy = (((float)y + 0.5f) / (float)args.eye_height - center.y) * 2.0f;
	const float r2 = dx * dx + dy * dy;
	const float a = args.lens_k1 * r2;
	const float b = args.lens_k2 * r2 * r2;
	if(a + b == 0.0f)
		return base;

	const float center_x = center.x * (float)args.eye_width - 0.5f;
	const float center_y = center.y * (float)args.eye_height - 0.5f;
	uint32_t output = 0xff000000u;
	for(uint32_t channel = 0; channel < 3u; ++channel)
	{
		uint32_t value = (base >> (channel * 8u)) & 0xffu;
		if(args.lens_chromatic_scale[channel] != 1.0f)
		{
			const float t = chromatic_source_scale(a, b, args.lens_chromatic_scale[channel]);
			value = postprocess_channel(args, eye,
				center_x + ((float)x - center_x) * t,
				center_y + ((float)y - center_y) * t, channel);
		}
		output |= value << (channel * 8u);
	}
	return output;
}

#ifdef __riscv

inline static void kernel(const TRaXKernelArgs& args)
{
	const uint pixels_per_eye = args.eye_width * args.eye_height;
	// Lens distortion is already in the RGB image. Only resample the chromatic
	// offsets and reconstruct missing foveated pixels in this stage.
	for(uint index = fchthrd(); index < args.framebuffer_size; index = fchthrd())
	{
		const uint eye = index / pixels_per_eye;
		const uint pixel = index % pixels_per_eye;
		const uint x = pixel % args.eye_width;
		const uint y = pixel / args.eye_width;
		args.postprocess_framebuffer[index] = postprocess_pixel(args, eye, x, y);
	}
}

int main()
{
	kernel(*(const TRaXKernelArgs*)TRAX_KERNEL_ARGS_ADDRESS);
	return 0;
}
#else
void postprocess(const TRaXKernelArgs& args)
{
	const uint32_t pixels_per_eye = args.eye_width * args.eye_height;
	for(uint32_t eye = 0; eye < args.eye_count; ++eye)
	{
		for(uint32_t y = 0; y < args.eye_height; ++y)
			for(uint32_t x = 0; x < args.eye_width; ++x)
				args.postprocess_framebuffer[eye * pixels_per_eye + y * args.eye_width + x] =
					postprocess_pixel(args, eye, x, y);
	}
}

#ifndef TRAX_POSTPROCESS_NO_MAIN
int main()
{
	return 0;
}
#endif
#endif

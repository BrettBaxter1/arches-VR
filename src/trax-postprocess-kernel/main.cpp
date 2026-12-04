#include "../trax-kernel/include.hpp"
#include "../trax-kernel/custom-instr.hpp"

inline static void kernel(const TRaXKernelArgs& args)
{
	const uint pixels_per_eye = args.eye_width * args.eye_height;
	// Samples already include lens distortion and chromatic correction. Only
	// reconstruct missing foveated pixels; at full rate this is an identity copy.
	for(uint index = fchthrd(); index < args.framebuffer_size; index = fchthrd())
	{
		const uint eye = index / pixels_per_eye;
		const uint pixel = index % pixels_per_eye;
		const uint x = pixel % args.eye_width;
		const uint y = pixel / args.eye_width;
		uint source_x;
		uint source_y;
		foveation_source_pixel(args, x, y, source_x, source_y);
		args.postprocess_framebuffer[index] =
			args.framebuffer[eye * pixels_per_eye + source_y * args.eye_width + source_x];
	}
}

#ifdef __riscv
int main()
{
	kernel(*(const TRaXKernelArgs*)TRAX_KERNEL_ARGS_ADDRESS);
	return 0;
}
#else
int main()
{
	return 0;
}
#endif

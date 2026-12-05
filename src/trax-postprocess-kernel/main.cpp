#include "postprocess.hpp"
#include "../trax-kernel/custom-instr.hpp"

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

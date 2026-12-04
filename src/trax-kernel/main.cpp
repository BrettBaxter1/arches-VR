#include "stdafx.hpp"

#include "include.hpp"
#include "intersect.hpp"
#include "custom-instr.hpp"

#ifndef __riscv
#include "sim-config.hpp"
#endif

inline static uint32_t encode_pixel(rtm::vec3 in)
{
	in = rtm::clamp(in, 0.0f, 1.0f);
	uint32_t out = 0u;
	out |= static_cast<uint32_t>(in.r * 255.0f + 0.5f) << 0;
	out |= static_cast<uint32_t>(in.g * 255.0f + 0.5f) << 8;
	out |= static_cast<uint32_t>(in.b * 255.0f + 0.5f) << 16;
	out |= 0xff << 24;
	return out;
}

inline rtm::vec3 palette(float t)
{
	t = rtm::clamp(t, 0.0, 1.0f);

	const rtm::vec3 k[] = {
		rtm::vec3( 000.13572138f, 000.09140261f, 000.10667330f),
		rtm::vec3( 004.61539260f, 002.19418839f, 012.64194608f),
		rtm::vec3(-042.66032258f, 004.84296658f,-060.58204836f),
		rtm::vec3( 132.13108234f,-014.18503333f, 110.36276771f),
		rtm::vec3(-152.94239396f, 004.27729857f,-089.90310912f),
		rtm::vec3( 059.28637943f, 002.82956604f, 027.34824973f)
	};
	
	float t_pow = t;
	rtm::vec3 color(k[1] * t + k[0]);
	for(uint i = 2; i < 6; ++i)
	{
		t_pow *= t;
		color += k[i] * t_pow;
	}

	return rtm::clamp(color);
}

#ifndef  __riscv
static std::atomic_uint node_steps = 0;
static std::atomic_uint prim_steps = 0;
#endif

inline static bool trace_scene(const TRaXKernelArgs& args, uint index,
	const rtm::Ray& ray, rtm::Hit& hit, IntersectStats& stats)
{
#if defined(__riscv) && (TRAX_USE_RT_CORE)
	_traceray<0x0u>(index, ray, hit);
#else
	intersect(args.nodes, args.ft_blocks, ray, hit, stats);
#endif
	return hit.t < ray.t_max;
}

inline static rtm::vec3 sample_albedo(const TRaXKernelArgs& args, const rtm::Hit& hit)
{
	const uint32_t mat_id = args.material_indices[hit.id];
	rtm::Material& mat = args.materials[mat_id];
	if(!mat.use_am)
		return mat.albedo;

	const rtm::uvec3 tci = args.tex_coord_indices[hit.id];
	const rtm::vec2 tc = args.tex_coords[tci[0]] * hit.bc[0] +
		args.tex_coords[tci[1]] * hit.bc[1] +
		args.tex_coords[tci[2]] * (1.0f - hit.bc[0] - hit.bc[1]);
	const rtm::vec4 albedo = sample2d(&mat.albedo_texture, tc);
	return rtm::vec3(albedo.x, albedo.y, albedo.z);
}

inline static rtm::vec3 trace_albedo(const TRaXKernelArgs& args, uint index,
	const rtm::Ray& ray, IntersectStats& stats)
{
	rtm::Hit hit(ray.t_max, rtm::vec2(0.0f), ~0u);
	if(!trace_scene(args, index, ray, hit, stats))
		return rtm::vec3(0.0f);
	// Preserve the existing untextured-material display in single-hit mode.
	if(!args.materials[args.material_indices[hit.id]].use_am)
		return rtm::vec3(1.0f, 0.0f, 1.0f);
	return sample_albedo(args, hit);
}

inline static rtm::vec3 trace_multibounce(const TRaXKernelArgs& args, uint index,
	rtm::Ray ray, uint32_t sample, IntersectStats& stats)
{
	if(ray.t_max <= ray.t_min)
		return rtm::vec3(0.0f);
	// Vary each path, sharing its seed across RGB rays to reduce color noise.
	rtm::RNG rng(index ^ rtm::RNG::hash(sample));
	rtm::vec3 radiance(0.0f);
	rtm::vec3 throughput(1.0f);
	for(uint32_t bounce = 0; ; ++bounce)
	{
		rtm::Hit hit(ray.t_max, rtm::vec2(0.0f), ~0u);
		if(!trace_scene(args, index, ray, hit, stats))
		{
			// A dim white environment also illuminates paths through openings.
			radiance += throughput * 0.2f;
			break;
		}

		const rtm::Material& mat = args.materials[args.material_indices[hit.id]];
		if(mat.model == rtm::Material::EMISSIVE)
		{
			radiance += throughput * mat.albedo;
			break;
		}

		const rtm::uvec3 vi = args.vertex_indices[hit.id];
		const rtm::vec3 v0 = args.vertices[vi[0]];
		rtm::vec3 normal = rtm::normalize(rtm::cross(
			args.vertices[vi[1]] - v0, args.vertices[vi[2]] - v0));
		if(rtm::dot(normal, ray.d) > 0.0f)
			normal = -normal;
		const rtm::vec3 albedo = rtm::clamp(sample_albedo(args, hit));
		const rtm::vec3 position = ray.o + ray.d * hit.t;
		const float epsilon = rtm::max(0.0001f, 0.00001f *
			rtm::max(rtm::abs(position.x), rtm::max(rtm::abs(position.y), rtm::abs(position.z))));
		const rtm::vec3 origin = position + normal * epsilon;

		const float cosine = rtm::dot(normal, args.light_dir);
		if(cosine > 0.0f)
		{
			rtm::Ray shadow;
			shadow.o = origin;
			shadow.d = args.light_dir;
			shadow.t_min = epsilon;
			shadow.t_max = T_MAX;
			rtm::Hit blocker(shadow.t_max, rtm::vec2(0.0f), ~0u);
			if(!trace_scene(args, index, shadow, blocker, stats))
				radiance += throughput * albedo * cosine;
		}
		if(bounce == args.max_bounces)
			break;

		// For a Lambertian BRDF sampled with a cosine-weighted hemisphere,
		// BRDF * cosine / PDF reduces to the surface albedo.
		throughput *= albedo;
		if(rtm::max(throughput.x, rtm::max(throughput.y, throughput.z)) <= 0.0f)
			break;
		ray.o = origin;
		ray.d = rtm::cosine_sample_hemisphere(normal, rng);
		ray.t_min = epsilon;
		ray.t_max = T_MAX;
	}
	return radiance;
}

inline static void kernel(const TRaXKernelArgs& args)
{
	const uint32_t pixels_per_eye = args.eye_width * args.eye_height;
	for (uint index = fchthrd(); index < args.framebuffer_size; index = fchthrd())
	{
		const uint32_t eye = index / pixels_per_eye;
		const uint32_t pixel = index % pixels_per_eye;
		const uint32_t x = pixel % args.eye_width;
		const uint32_t y = pixel / args.eye_width;
		const uint fb_index = index;

		// Fixed foveated sampling: only representative pixels in the middle
		// and peripheral regions launch rays. The post-process kernel fills the
		// skipped pixels from these already lens-corrected RGB samples.
		if(!foveation_should_trace(args, x, y))
		{
			args.framebuffer[fb_index] = 0xff000000u;
			continue;
		}
		
		IntersectStats stats;
		rtm::vec3 samples[3];
		rtm::vec3 color(0.0f);
		uint32_t traced_slots = 0u;
		for(uint32_t channel = 0; channel < 3u; ++channel)
		{
			const uint32_t slot = lens_ray_slot(args, channel);
			if(slot == traced_slots)
			{
				const rtm::Ray ray = args.pregen_rays ?
					args.rays[(uint64_t)slot * args.framebuffer_size + fb_index] :
					generate_lens_ray(args, eye, x, y, channel);
				if(args.multi_bounce)
				{
					rtm::vec3 sum(0.0f);
					for(uint32_t sample = 0; sample < args.samples_per_pixel; ++sample)
						sum += trace_multibounce(args, index, ray, sample, stats);
					samples[slot] = sum / static_cast<float>(args.samples_per_pixel);
				}
				else
					samples[slot] = trace_albedo(args, index, ray, stats);
				++traced_slots;
			}
			color[channel] = samples[slot][channel];
		}
		args.framebuffer[fb_index] = encode_pixel(color);
	#ifndef __riscv
		node_steps += stats.node_steps;
		prim_steps += stats.prim_steps;
	#endif
	}
}

inline static void mandelbrot(const TRaXKernelArgs& args)
{
	constexpr uint MAX_ITERS = 100;
	const uint32_t pixels_per_eye = args.eye_width * args.eye_height;
	for(uint index = fchthrd(); index < args.framebuffer_size; index = fchthrd())
	{
		rtm::Ray ray = args.rays[index];

		// convert 1-d loop in to 2-d loop indices
		const uint32_t pixel = index % pixels_per_eye;
		const int i = pixel / args.eye_width;
		const int j = pixel % args.eye_width;

		float zreal = 0.0f;
		float zimag = 0.0f;
		float creal = (j - args.eye_width / 1.4f) / (args.eye_width / 2.0f);
		float cimag = (i - args.eye_height / 2.0f) / (args.eye_height / 2.0f);

		float lengthsq;
		uint k = 0;
		do
		{
			float temp = (zreal * zreal) - (zimag * zimag) + creal;
			zimag = (2.0f * zreal * zimag) + cimag;
			zreal = temp;
			lengthsq = (zreal * zreal) + (zimag * zimag);
			++k;
		}
		while(lengthsq < 4.f && k < MAX_ITERS);

		if(k == MAX_ITERS)
			k = 0;

		args.framebuffer[index] = encode_pixel(k / (float)MAX_ITERS);
	}
}

#ifdef __riscv 
int main()
{
	kernel(*(const TRaXKernelArgs*)TRAX_KERNEL_ARGS_ADDRESS);
	return 0;
}
#else

int main(int argc, char* argv[])
{
	//Same shared --key=value argument system and scene table as the arches
	//simulator, so a native run and a simulated run are configured identically.
	Arches::SimulationConfig sim_config;
	sim_config.parse(argc, argv);

	std::string scene_name = sim_config.get_string("scene-name");
	std::string dataset_dir = sim_config.get_string("dataset-dir");
	uint pregen_bounce = sim_config.get_int("pregen-bounce");

	TRaXKernelArgs args{};
	args.framebuffer_width = sim_config.render_width;
	args.framebuffer_height = sim_config.render_height;
	args.eye_width = args.framebuffer_width;
	args.eye_height = args.framebuffer_height;
	args.eye_count = 2;
	args.display_width = sim_config.get_int("framebuffer-width");
	args.display_height = sim_config.get_int("framebuffer-height");
	const uint32_t pixels_per_eye = args.eye_width * args.eye_height;
	args.framebuffer_size = args.eye_count * pixels_per_eye;
	std::vector<uint32_t> fb_vec(args.framebuffer_size);
	args.framebuffer = fb_vec.data();

	args.pregen_rays = sim_config.get_int("pregen-rays");
	args.multi_bounce = sim_config.get_int("multi-bounce") != 0;
	args.max_bounces = sim_config.get_int("max-bounces");
	args.samples_per_pixel = sim_config.get_int("samples-per-pixel");
	//SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS);

	args.light_dir = rtm::normalize(rtm::vec3(4.5f, 42.5f, 5.0f));
	args.camera = sim_config.camera;
	args.cameras[0] = sim_config.cameras[0];
	args.cameras[1] = sim_config.cameras[1];
	args.projection_offsets[0] = sim_config.projection_offsets[0];
	args.projection_offsets[1] = sim_config.projection_offsets[1];
	args.lens_centers[0] = rtm::vec2(0.5f, 0.5f);
	args.lens_centers[1] = rtm::vec2(0.5f, 0.5f);
	args.lens_k1 = sim_config.get_float("lens-k1");
	args.lens_k2 = sim_config.get_float("lens-k2");
	args.lens_chromatic_scale[0] = sim_config.get_float("lens-chromatic-red");
	args.lens_chromatic_scale[1] = sim_config.get_float("lens-chromatic-green");
	args.lens_chromatic_scale[2] = sim_config.get_float("lens-chromatic-blue");
	args.foveation_center = rtm::vec2(sim_config.get_float("foveation-center-x"),
		sim_config.get_float("foveation-center-y"));
	args.foveation_inner_radius = sim_config.get_float("foveation-inner-radius");
	args.foveation_outer_radius = sim_config.get_float("foveation-outer-radius");
	args.foveation_mid_rate = sim_config.get_int("foveation-mid-rate");
	args.foveation_outer_rate = sim_config.get_int("foveation-outer-rate");

	std::string mesh_path = dataset_dir + "/" + scene_name + ".obj";
	std::string bvh_cache_path = dataset_dir + "/cache/" + scene_name + ".bvh";

	rtm::Mesh mesh(mesh_path);

#if 0
	for(uint32_t i = 4; i < 5; ++i)
	{
		rtm::BVH::BuildArgs ba;
		ba.cache_path = bvh_cache_path.c_str();
		ba.width = 7;
		ba.build_method = rtm::BVH::SAH;
		ba.silent = false;

		ba.max_prims_merge = rtm::BVH::MAX_FTB;
		ba.merge_nodes = true;
		ba.merge_leafs = true;

		if(i == 0)
		{
			printf("\nGreedy Collapse-----------------------------------------------------------------\n");
			ba.leaf_cost = rtm::BVH::LINEAR;
			ba.max_prims_collapse = 3;
			ba.collapse_method = rtm::BVH::GREEDY;
		}

		if(i == 1)
		{
			printf("\nDynamic Collapse----------------------------------------------------------------\n");
			ba.leaf_cost = rtm::BVH::LINEAR;
			ba.max_prims_collapse = 3;
			ba.collapse_method = rtm::BVH::DYNAMIC;
		}

		if(i == 2)
		{
			printf("\nCompression-aware Greedy Collapse-----------------------------------------------\n");
			ba.leaf_cost = 2;
			ba.max_prims_collapse = rtm::BVH::MAX_FTB;
			ba.collapse_method = rtm::BVH::GREEDY;
		}

		if(i == 3)
		{
			printf("\nCompression-aware Dynamic Collapse----------------------------------------------\n");
			ba.leaf_cost = 2;
			ba.max_prims_collapse = rtm::BVH::MAX_FTB;
			ba.collapse_method = rtm::BVH::DYNAMIC;
		}

		if(i == 4)
		{
			printf("\nCompression-aware Dynamic Collapse----------------------------------------------\n");
			ba.leaf_cost = rtm::BVH::LINEAR;
			ba.max_prims_collapse = 1;
			ba.collapse_method = rtm::BVH::DYNAMIC;
			ba.merge_nodes = false;
			ba.merge_leafs = false;
		}


		float node_collapse_time = 0.0f, leaf_collapse_time = 0.0f, node_merge_time = 0.0f, leaf_merge_time = 0.0f;
		for(uint j = 0; j < 16; ++j)
		{
			rtm::Mesh mesh_cpy(mesh);
			rtm::BVH b(mesh_cpy, ba);
			node_collapse_time += b.node_collapse_time;
			leaf_collapse_time += b.leaf_collapse_time;
			node_merge_time += b.node_merge_time;
			leaf_merge_time += b.leaf_merge_time;
			ba.silent = true;
		}
		printf("BVHN: Leaf Collapse Time: %.1fms\n", leaf_collapse_time / 16);
		printf("BVHN: Node Collapse Time: %.1fms\n", node_collapse_time / 16);
		printf("BVHN: Node Merge Time: %.1fms\n", node_merge_time / 16);
		printf("BVHN: Leaf Merge Time: %.1fms\n", leaf_merge_time / 16);
		float total_time = leaf_collapse_time + node_collapse_time + node_merge_time + leaf_merge_time;
		printf("BVHN: Total Time: %.1fms\n", total_time / 16);
	}
	printf("\n\n");
#endif
	//6909.8 //5259.9
	rtm::CWBVH bvh(mesh, bvh_cache_path.c_str(), sim_config.get_int("bvh-preset"), sim_config.get_int("bvh-merging"));
	args.nodes = bvh.nodes.data();

#if USE_HECWBVH_V1
	args.ftbs = (rtm::FTB*)args.nodes;
#else
	args.ft_blocks = bvh.ftbs.data();
#endif

	std::vector<rtm::Ray> rays;
	if(args.pregen_rays)
	{
		pregen_lens_rays(args, args.nodes, args.ft_blocks, mesh, pregen_bounce, rays);
		args.rays = rays.data();
	}

	args.vertex_indices = mesh.vertex_indices.data();
	args.normal_indices = mesh.normal_indices.data();
	args.tex_coord_indices = mesh.tex_coord_indices.data();

	args.vertices = mesh.vertices.data();
	args.normals = mesh.normals.data();
	args.tex_coords = mesh.tex_coords.data();

	args.material_indices = mesh.material_indices.data();
	args.materials = mesh.materials.data();

	printf("\nStarting Traversal\n");
	auto start = std::chrono::high_resolution_clock::now();

	std::vector<std::thread> threads;
	uint thread_count = 1;
	thread_count = max(std::thread::hardware_concurrency() - 2u, 1u);
	for (uint i = 1; i < thread_count; ++i) threads.emplace_back(kernel, args);
	kernel(args);
	for (uint i = 1; i < thread_count; ++i) threads[i - 1].join();

	auto stop = std::chrono::high_resolution_clock::now();
	auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(stop - start);
	printf("Runtime: %dms\n", (uint)duration.count());
	printf("Node steps: %5.2f\n", (float)node_steps.load() / args.framebuffer_size);
	printf("Prim steps: %5.2f\n", (float)prim_steps.load() / args.framebuffer_size);
	printf("Memory Traffic: %.1f B/ray\n", (float)(node_steps.load() + prim_steps.load()) * sizeof(rtm::CWBVH::Node) / args.framebuffer_size);

#if 0
	std::vector<uint32_t> sorted(fb_vec);
	std::sort(sorted.begin(), sorted.end());
	uint32_t lo10 = sorted[args.framebuffer_size / 10];
	uint32_t hi10 = sorted[args.framebuffer_size * 9 / 10];
	printf("Lo: %d\n", lo10);
	printf("Hi: %d\n", hi10);
	printf("Div: %d\n", hi10 - lo10);

	//138624
	for(uint32_t i = 0; i < args.framebuffer_size; ++i)
		args.framebuffer[i] = encode_pixel(palette((args.framebuffer[i] - 4464.0f) / (8664.0f - 4464.0f)));
#endif

	// Native TRaX does not run the post-process kernel, so reconstruct the
	// skipped fixed-foveation samples before writing its output images.
	if(args.foveation_mid_rate > 1u || args.foveation_outer_rate > 1u)
	{
		for(uint32_t eye = 0; eye < args.eye_count; ++eye)
		{
			uint32_t* eye_framebuffer = args.framebuffer + eye * pixels_per_eye;
			for(uint32_t y = 0; y < args.eye_height; ++y)
			{
				for(uint32_t x = 0; x < args.eye_width; ++x)
				{
					if(foveation_should_trace(args, x, y))
						continue;
					uint32_t source_x;
					uint32_t source_y;
					foveation_source_pixel(args, x, y, source_x, source_y);
					eye_framebuffer[y * args.eye_width + x] =
						eye_framebuffer[source_y * args.eye_width + source_x];
				}
			}
		}
	}

	stbi_flip_vertically_on_write(true);
	const uint32_t crop_x = (args.eye_width - args.display_width) / 2;
	const uint32_t crop_y = (args.eye_height - args.display_height) / 2;
	std::vector<uint32_t> display_framebuffer(args.display_width * args.display_height * 2);
	for(uint32_t eye = 0; eye < args.eye_count; ++eye)
	{
		const uint32_t* source = args.framebuffer + eye * pixels_per_eye;
		uint32_t* destination = display_framebuffer.data() + eye * args.display_width * args.display_height;
		for(uint32_t y = 0; y < args.display_height; ++y)
			for(uint32_t x = 0; x < args.display_width; ++x)
				destination[y * args.display_width + x] = source[(y + crop_y) * args.eye_width + x + crop_x];
	}
	stbi_write_png("trax-left.png", args.display_width, args.display_height, 4, display_framebuffer.data(), 0);
	stbi_write_png("trax-right.png", args.display_width, args.display_height, 4,
		display_framebuffer.data() + args.display_width * args.display_height, 0);

	return 0;
}
#endif

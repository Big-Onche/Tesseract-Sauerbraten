#include "../../engine/engine.h"
#include "../profiler.h"
#include "internal.h"

#include <algorithm>
#include <cstddef>

extern bool hasext(const char *ext);

namespace renderer
{
    namespace raytracing
    {
        namespace
        {
            constexpr int GROUP_SIZE = 64, WARMUP = 4, SAMPLES = 100, SAMPLES_PER_FRAME = 10;
            constexpr uint NO_HIT = ~0u;
            static_assert(RT_RAYS_PER_WORKLOAD % GROUP_SIZE == 0, "Benchmark workloads must contain whole GPU workgroups");
            const char *const layouts[] = { "binary", "CWBVH" };
            enum Kernel { BINARY_KERNEL, REFERENCE_KERNEL, LEGACY_KERNEL, KERNEL_COUNT };
            const char *const kernels[] = { "binary", "TinyBVH CWBVH", "legacy CWBVH" };
            const char *const workloads[] = { "camera", "reflection", "incoherent", "collision", "visibility" };

            struct BenchmarkProgram
            {
                GLuint name = 0;
                GLint rayoffset = -1, anyhit = -1, scenebase = -1;
            };

            struct Benchmark
            {
                Storage scenes[LAYOUT_COUNT];
                BenchmarkProgram programs[2];
                GLuint buffers[2] = {}, queries[2*SAMPLES + 1] = {};
                GLuint uploadqueries[2*LAYOUT_COUNT] = {};
                int kernel = BINARY_KERNEL, workload = 0, mode = 0, submitted = 0;
                bool pending = false, validate = false, uploadpending = false;
                uint layoutmismatches = 0, kernelmismatches = 0, cpumismatches = 0, tiedprimitives = 0;
                std::vector<Hit> binary[2][RT_WORKLOADS], referencekernel[2][RT_WORKLOADS];
                std::vector<Hit> reference, result;
            };

            Benchmark run;

            static_assert(sizeof(Ray) == 48 && offsetof(Ray, direction) == 16 && offsetof(Ray, mask) == 32 && sizeof(Hit) == 32 &&
                          offsetof(Hit, primitive) == 12 && offsetof(Hit, instance) == 16, "Invalid benchmark buffer layout");

            float random01(uint &state)
            {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                return float(state >> 8) * (1.0f / 16777216.0f);
            }

            vec randomdirection(uint &state)
            {
                const float z = 2*random01(state) - 1, angle = 2*PI*random01(state), radius = sqrtf(max(0.0f, 1 - z*z));
                return vec(radius*cosf(angle), radius*sinf(angle), z);
            }

            std::vector<Ray> makerays()
            {
                std::vector<Ray> rays;
                rays.reserve(RT_WORKLOADS*RT_RAYS_PER_WORKLOAD);
                uint random = 0x4ab1579du;
                const float extent = float(worldsize), vertical = tanf(fovy*RAD*0.5f);
                loopi(RT_WORKLOADS) loopj(RT_RAYS_PER_WORKLOAD)
                {
                    float x = 2*random01(random) - 1, y = 2*random01(random) - 1;
                    vec origin = camera1->o, direction = randomdirection(random);
                    float maximum = extent*2;
                    if(i == 0) direction = vec(camdir).add(vec(camright).mul(x*vertical*aspect)).add(vec(camup).mul(y*vertical)).normalize();
                    else if(i == 2 || i == 4)
                    {
                        float z = random01(random);
                        origin = vec((x + 1)*0.5f, (y + 1)*0.5f, z).mul(extent);
                        if(i == 4)
                        {
                            if(j%8 == 0) direction = vec(0, 0, j%16 == 0 ? -1 : 1);
                            maximum = extent*4;
                        }
                    }
                    else if(i == 3) maximum = 16.0f;
                    rays.push_back({ origin, 0.001f, direction, maximum, PARTICLE_VISIBLE });
                }
                return rays;
            }

            bool matches(const Hit &a, const Hit &b, bool anyhit, bool probe)
            {
                if(a.primitive == NO_HIT || b.primitive == NO_HIT) return a.primitive == b.primitive;
                if(anyhit) return true;
                if(probe && (a.instance != b.instance || a.primitive != b.primitive)) return false;
                float tolerance = 0.001f + 2e-6f*max(fabsf(a.distance), fabsf(b.distance));
                if(!(fabsf(a.distance - b.distance) <= tolerance)) return false;
                // Equal-distance primitives can differ at shared edges or on coplanar faces.
                return a.primitive != b.primitive || (fabsf(a.u - b.u) <= 0.002f && fabsf(a.v - b.v) <= 0.002f);
            }

            void compareresults()
            {
                uint layoutmismatches = 0, kernelmismatches = 0, cpumismatches = 0;
                const bool anyhit = run.mode != 0;
                std::vector<Hit> &binary = run.binary[run.mode][run.workload];
                std::vector<Hit> &referencekernel = run.referencekernel[run.mode][run.workload];
                const size_t first = size_t(run.workload)*RT_RAYS_PER_WORKLOAD;
                loopi(RT_RAYS_PER_WORKLOAD)
                {
                    const Hit &hit = run.result[i];
                    const bool probe = run.workload == 2 && i < RT_VALIDATION_PROBES;
                    if(run.kernel != BINARY_KERNEL)
                    {
                        if(!matches(hit, binary[i], anyhit, probe)) ++layoutmismatches;
                        else if(!anyhit && hit.primitive != binary[i].primitive) ++run.tiedprimitives;
                    }
                    if(run.kernel == LEGACY_KERNEL && !matches(hit, referencekernel[i], anyhit, probe)) ++kernelmismatches;
                    if(run.validate && !matches(hit, run.reference[first + i], anyhit, probe)) ++cpumismatches;
                }
                if(run.kernel == BINARY_KERNEL) binary = run.result;
                else if(run.kernel == REFERENCE_KERNEL) referencekernel = run.result;
                else
                {
                    std::vector<Hit>().swap(binary);
                    std::vector<Hit>().swap(referencekernel);
                }
                run.layoutmismatches += layoutmismatches;
                run.kernelmismatches += kernelmismatches;
                run.cpumismatches += cpumismatches;
                if(run.kernel != BINARY_KERNEL || run.validate)
                    conoutf("RT %s %s %s, binary mismatches %u, TinyBVH CWBVH mismatches %u, CPU mismatches %u",
                            kernels[run.kernel], workloads[run.workload], anyhit ? "AnyHit" : "ClosestHit",
                            layoutmismatches, kernelmismatches, cpumismatches);
            }

            void submit()
            {
                struct Binding { GLint name; GLint64EXT offset, size; } previous[4] = {};
                GLint previousprogram = 0, previousbuffer = 0;
                glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previousbuffer);
                loopi(4)
                {
                    Binding &binding = previous[i];
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, 6 + i, &binding.name);
                    if(!binding.name) continue;
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, 6 + i, &binding.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, 6 + i, &binding.size);
                }

                const BenchmarkProgram &program = run.programs[run.kernel == LEGACY_KERNEL];
                glUseProgram_(program.name);
                glUniform1ui_(program.rayoffset, uint(run.workload)*RT_RAYS_PER_WORKLOAD);
                glUniform1i_(program.anyhit, run.mode);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6, run.buffers[0]);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 7, run.buffers[1]);
                bind(run.scenes[run.kernel == BINARY_KERNEL ? BINARY : CWBVH], program.scenebase);

                if(!run.validate)
                {
                    if(!run.submitted) loopi(WARMUP)
                    {
                        glDispatchCompute_(RT_RAYS_PER_WORKLOAD/GROUP_SIZE, 1, 1);
                        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                    }
                    const int end = min(run.submitted + SAMPLES_PER_FRAME, SAMPLES);
                    for(int i = run.submitted; i < end; ++i)
                    {
                        glQueryCounter_(run.queries[2*i], GL_TIMESTAMP);
                        glDispatchCompute_(RT_RAYS_PER_WORKLOAD/GROUP_SIZE, 1, 1);
                        glQueryCounter_(run.queries[2*i + 1], GL_TIMESTAMP);
                        glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                    }
                    run.submitted = end;
                }
                else glDispatchCompute_(RT_RAYS_PER_WORKLOAD/GROUP_SIZE, 1, 1);

                run.pending = run.validate || run.submitted == SAMPLES;
                if(run.pending)
                {
                    glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                    glQueryCounter_(run.queries[2*SAMPLES], GL_TIMESTAMP);
                }
                loopi(4)
                {
                    const Binding &binding = previous[i];
                    if(binding.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, 6 + i, GLuint(binding.name),
                                                        GLintptr(binding.offset), GLsizeiptr(binding.size));
                    else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6 + i, GLuint(binding.name));
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previousbuffer));
                glUseProgram_(GLuint(previousprogram));
            }

            void reporttiming()
            {
                double times[SAMPLES], sum = 0;
                int count = 0;
                loopi(SAMPLES)
                {
                    uint64_t start = profiling::queryresult(run.queries[2*i]), end = profiling::queryresult(run.queries[2*i + 1]);
                    if(end <= start) continue;
                    times[count] = double(end - start)*1e-6;
                    sum += times[count++];
                }
                if(!count)
                {
                    conoutf(CON_WARN, "RT GPU timestamps did not produce samples");
                    return;
                }
                std::sort(times, times + count);
                double average = sum/count;
                conoutf("RT %s %s %s, AVG %.3f ms, P95 %.3f ms, P99 %.3f ms, %.2f MRays/s (%d samples)", kernels[run.kernel],
                        workloads[run.workload], run.mode ? "AnyHit" : "ClosestHit", average, times[(95*count + 99)/100 - 1],
                        times[(99*count + 99)/100 - 1], RT_RAYS_PER_WORKLOAD/(1000.0*average), count);
            }

            bool allocatequeries()
            {
                if(!run.validate) glGenQueries_(2*SAMPLES, run.queries);
                glGenQueries_(1, run.queries + 2*SAMPLES);
                return run.queries[2*SAMPLES] && (run.validate || run.queries[2*SAMPLES - 1]);
            }

            bool uploadscenes(const Scene &scene, double (&times)[LAYOUT_COUNT])
            {
                glGenQueries_(2*LAYOUT_COUNT, run.uploadqueries);
                if(!run.uploadqueries[2*LAYOUT_COUNT - 1]) return false;
                loopi(LAYOUT_COUNT)
                {
                    glQueryCounter_(run.uploadqueries[2*i], GL_TIMESTAMP);
                    if(!upload(scene, i, run.scenes[i], &times[i])) return false;
                    glQueryCounter_(run.uploadqueries[2*i + 1], GL_TIMESTAMP);
                }
                run.uploadpending = true;
                return true;
            }
        }

        void startbenchmark(bool validate)
        {
            if(run.programs[0].name || benchmarkbusy() || mainmenu || !camera1 || !supported() || !profiling::timestampsupported() ||
               !glGetIntegeri_v_ || !glGetInteger64i_v_ || !glBindBufferRange_ || !glGetBufferSubData_ || !glDispatchCompute_ ||
               !glMemoryBarrier_ || !glUniform1ui_)
            {
                conoutf(CON_WARN, "Ray tracing comparison requires an active map, compute shaders and GPU timestamps, with no comparison pending");
                return;
            }
            GLint blocks = 0;
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &blocks);
            if(blocks < BUFFER_COUNT + 2)
            {
                conoutf(CON_WARN, "Ray tracing comparison requires four compute shader storage blocks");
                return;
            }
            std::vector<Ray> rays = makerays();
            if(requestbenchmark(rays, validate)) conoutf("Queued ray tracing %s", validate ? "CPU/GPU validation" : "GPU benchmark");
            else conoutf(CON_WARN, "Could not queue ray tracing comparison");
        }

        void benchmarkready(Scene &scene)
        {
            if(scene.triangles.empty())
            {
                conoutf(CON_WARN, "Ray tracing comparison found no map triangles");
                return;
            }
            const char *source = getalias("rtbenchmarksource");
            if(!source || !*source)
            {
                conoutf(CON_WARN, "Ray tracing benchmark shader source is missing");
                return;
            }
            loopi(2)
            {
                const char *sources[] = { "#version 430\n", i ? "#define RT_CWBVH_LEGACY\n" : "", source };
                BenchmarkProgram &program = run.programs[i];
                program.name = compilecomputeprogram(i ? "rtbenchmark legacy" : "rtbenchmark", sources, 3);
                if(program.name)
                {
                    program.rayoffset = glGetUniformLocation_(program.name, "rayOffset");
                    program.anyhit = glGetUniformLocation_(program.name, "anyHit");
                    program.scenebase = glGetUniformLocation_(program.name, "rtSceneBase");
                }
                if(program.rayoffset < 0 || program.anyhit < 0 || program.scenebase < 0)
                {
                    cancelbenchmark();
                    return;
                }
            }
            run.validate = scene.validate;
            double times[LAYOUT_COUNT] = {};
            if(!allocatequeries() || !uploadscenes(scene, times))
            {
                cancelbenchmark();
                conoutf(CON_WARN, "Could not allocate ray tracing comparison resources");
                return;
            }

            run.result.resize(RT_RAYS_PER_WORKLOAD);
            run.reference.swap(scene.reference);
            GLint previousbuffer = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previousbuffer);
            glGenBuffers_(2, run.buffers);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, run.buffers[0]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(scene.rays.size()*sizeof(Ray)), scene.rays.data(), GL_STATIC_DRAW);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, run.buffers[1]);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(run.result.size()*sizeof(Hit)), NULL, GL_STREAM_READ);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previousbuffer));
            if(glGetError() != GL_NO_ERROR)
            {
                cancelbenchmark();
                conoutf(CON_WARN, "Could not allocate ray tracing comparison ray buffers");
                return;
            }

            conoutf("RT shared CPU build %.2f ms, %u triangles", scene.buildms, uint(scene.triangles.size()));
            loopi(LAYOUT_COUNT)
                conoutf("RT %s, %u nodes, conversion %.2f ms, upload submission %.2f ms, scene %.2f MiB", layouts[i], scene.layouts[i].nodes,
                        scene.layouts[i].conversionms, times[i], run.scenes[i].bytes/(1024.0*1024.0));
            const auto total = bytes() + run.scenes[BINARY].bytes + run.scenes[CWBVH].bytes +
                               scene.rays.size()*sizeof(Ray) + run.result.size()*sizeof(Hit);
            conoutf("RT total GPU buffer allocation %.2f MiB (resident scene, comparison layouts, rays and results)", total/(1024.0*1024.0));
            if(hasext("GL_NVX_gpu_memory_info"))
            {
                GLint capacity = 0, available = 0;
                glGetIntegerv(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &capacity);
                glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &available);
                conoutf("RT driver-reported GPU memory in use %.2f MiB", max(0, capacity - available)/1024.0);
            }
        }

        void pollbenchmark()
        {
            if(!run.programs[0].name) return;
            if(run.uploadpending)
            {
                if(!profiling::queryready(run.uploadqueries[2*LAYOUT_COUNT - 1])) return;
                loopi(LAYOUT_COUNT)
                {
                    uint64_t start = profiling::queryresult(run.uploadqueries[2*i]);
                    uint64_t finish = profiling::queryresult(run.uploadqueries[2*i + 1]);
                    if(finish >= start) conoutf("RT %s GPU upload interval %.3f ms", layouts[i], double(finish - start)*1e-6);
                }
                run.uploadpending = false;
            }
            if(!run.pending)
            {
                submit();
                return;
            }
            if(!profiling::queryready(run.queries[2*SAMPLES])) return;
            if(!run.validate) reporttiming();

            GLint previous = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
            glBindBuffer_(GL_COPY_READ_BUFFER, run.buffers[1]);
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, GLsizeiptr(run.result.size()*sizeof(Hit)), run.result.data());
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(previous));
            compareresults();
            run.pending = false;
            run.submitted = 0;
            if(++run.mode < 2) return;
            run.mode = 0;
            if(++run.workload < RT_WORKLOADS) return;
            run.workload = 0;
            if(++run.kernel < KERNEL_COUNT) return;
            if(run.validate)
                conoutf("RT validation complete, %u binary/CWBVH, %u TinyBVH/legacy and %u CPU/GPU disagreements",
                        run.layoutmismatches, run.kernelmismatches, run.cpumismatches);
            else conoutf("RT benchmark complete, %u binary/CWBVH and %u TinyBVH/legacy disagreements",
                         run.layoutmismatches, run.kernelmismatches);
            if(run.tiedprimitives) conoutf("RT layouts selected different primitives at %u equal-distance hits", run.tiedprimitives);
            cancelbenchmark();
        }

        void cancelbenchmark()
        {
            if(!run.programs[0].name) return;
            for(const BenchmarkProgram &program : run.programs) if(program.name) glDeleteProgram_(program.name);
            glDeleteBuffers_(2, run.buffers);
            glDeleteQueries_(2*SAMPLES + 1, run.queries);
            glDeleteQueries_(2*LAYOUT_COUNT, run.uploadqueries);
            release(run.scenes[CWBVH]);
            release(run.scenes[BINARY]);
            run = {};
        }

        ICOMMAND(rtbenchmark, "", (), startbenchmark(false));
        ICOMMAND(rtvalidate, "", (), startbenchmark(true));
    }
}

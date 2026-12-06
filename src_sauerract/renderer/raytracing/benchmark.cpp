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
            const char *const layouts[] = { "binary", "TinyBVH CWBVH" };
            const char *const workloads[] = { "camera", "reflection", "incoherent", "collision", "visibility" };

            struct Program
            {
                GLuint name = 0;
                GLint rayoffset = -1, anyhit = -1, scenebase = -1;
            };

            struct Benchmark
            {
                Storage scenes[LAYOUT_COUNT];
                Program program, legacy;
                GLuint buffers[2] = {}, queries[2*SAMPLES + 1] = {};
                GLuint uploadqueries[2*LAYOUT_COUNT] = {};
                int slot = 0, edgecomparisonlayout = -1, workload = 0, mode = 0, submitted = 0;
                bool pending = false, validate = false, materials = false, uploadpending = false;
                uint materialsrevision = 0;
                int materialtime = 0;
                uint layoutmismatches = 0, cpumismatches = 0, tiedprimitives = 0;
                uint cutoutaccepted = 0, cutoutrejected = 0, acceptancemismatches = 0;
                std::vector<Hit> baseline[2][RT_WORKLOADS];
                std::vector<Hit> reference, result;
            };

            Benchmark run;

            int sceneformat(int slot)
            {
                return run.edgecomparisonlayout < 0 ? slot : run.edgecomparisonlayout;
            }

            const char *variant(int slot)
            {
                return run.edgecomparisonlayout < 0 ? layouts[slot] : slot == 0 ? "precomputed edges" : "legacy vertices";
            }

            bool compile(Program &program, const char *source, const char *defines, bool legacy)
            {
                const char *sources[] = { "#version 430\n", defines, legacy ? "#define RT_LEGACY_TRIANGLE_VERTICES\n" : "", source };
                program.name = compilecomputeprogram(legacy ? "rtbenchmarklegacyvertices" : "rtbenchmark", sources, 4);
                if(!program.name) return false;
                program.rayoffset = glGetUniformLocation_(program.name, "rayOffset");
                program.anyhit = glGetUniformLocation_(program.name, "anyHit");
                program.scenebase = glGetUniformLocation_(program.name, "rtSceneBase");
                return program.rayoffset >= 0 && program.anyhit >= 0 && program.scenebase >= 0;
            }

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
                return a.instance != b.instance || a.primitive != b.primitive || (fabsf(a.u - b.u) <= 0.002f && fabsf(a.v - b.v) <= 0.002f);
            }

            void compareresults()
            {
                uint layoutmismatches = 0, cpumismatches = 0, acceptancemismatches = 0;
                const bool anyhit = run.mode != 0;
                std::vector<Hit> &baseline = run.baseline[run.mode][run.workload];
                const size_t first = size_t(run.workload)*RT_RAYS_PER_WORKLOAD;
                loopi(RT_RAYS_PER_WORKLOAD)
                {
                    const Hit &hit = run.result[i];
                    if(run.materials && (anyhit ? hit.padding[2] != 0 : (hit.padding[2] & 4u) != 0)) ++acceptancemismatches;
                    const bool probe = !run.materials && run.workload == 2 && i < RT_VALIDATION_PROBES;
                    if(run.slot == 1)
                    {
                        const Hit &reference = baseline[i];
                        if(!matches(hit, reference, anyhit, probe || run.edgecomparisonlayout >= 0)) ++layoutmismatches;
                        else if(!anyhit && hit.primitive != NO_HIT)
                        {
                            if(hit.primitive == reference.primitive && hit.instance == reference.instance)
                            {
                                if(hit.padding[0] != reference.padding[0] || hit.padding[1] != reference.padding[1] ||
                                   (run.edgecomparisonlayout >= 0 && ((hit.padding[2] ^ reference.padding[2]) & 8u))) ++layoutmismatches;
                            }
                            else ++run.tiedprimitives;
                        }
                    }
                    else if(run.materials && !anyhit)
                    {
                        if((hit.padding[2] & 3u) == 1) ++run.cutoutaccepted;
                        if((hit.padding[2] & 3u) == 2) ++run.cutoutrejected;
                    }
                    if(run.validate && !run.materials && !matches(hit, run.reference[first + i], anyhit, probe)) ++cpumismatches;
                }
                if(run.slot == 0) baseline = run.result;
                else std::vector<Hit>().swap(baseline);
                run.layoutmismatches += layoutmismatches;
                run.cpumismatches += cpumismatches;
                run.acceptancemismatches += acceptancemismatches;
                if(run.slot == 1 || run.validate)
                {
                    if(run.materials)
                        conoutf("RT %s %s %s, comparison mismatches %u, legacy acceptance mismatches %u", variant(run.slot),
                                workloads[run.workload], anyhit ? "AnyHit" : "ClosestHit", layoutmismatches, acceptancemismatches);
                    else
                        conoutf("RT %s %s %s, comparison mismatches %u, CPU mismatches %u", variant(run.slot), workloads[run.workload],
                                anyhit ? "AnyHit" : "ClosestHit", layoutmismatches, cpumismatches);
                }
            }

            void submit()
            {
                struct Binding { GLint name; GLint64EXT offset, size; } previous[REFLECTION_HANDLE_BINDING - 5] = {};
                const int bindingcount = run.materials ? int(sizeof(previous)/sizeof(previous[0])) : 4;
                GLint previousprogram = 0, previousbuffer = 0;
                glGetIntegerv(GL_CURRENT_PROGRAM, &previousprogram);
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previousbuffer);
                loopi(bindingcount)
                {
                    Binding &binding = previous[i];
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, 6 + i, &binding.name);
                    if(!binding.name) continue;
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, 6 + i, &binding.offset);
                    glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, 6 + i, &binding.size);
                }

                const Program &program = run.legacy.name && run.slot == 1 ? run.legacy : run.program;
                glUseProgram_(program.name);
                glUniform1ui_(program.rayoffset, uint(run.workload)*RT_RAYS_PER_WORKLOAD);
                glUniform1i_(program.anyhit, run.mode);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6, run.buffers[0]);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 7, run.buffers[1]);
                bind(run.scenes[run.slot], program.scenebase);
                if(run.materials)
                {
                    bindbindlessmaterials();
                    glUniform1f_(glGetUniformLocation_(program.name, "rtTime"), float(run.materialtime));
                }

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
                loopi(bindingcount)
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
                conoutf("RT %s %s %s, AVG %.3f ms, P95 %.3f ms, P99 %.3f ms, %.2f MRays/s (%d samples)", variant(run.slot),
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
                    if(!upload(scene, sceneformat(i), run.scenes[i], times[i], run.uploadqueries + 2*i, run.legacy.name && i == 1)) return false;
                }
                run.uploadpending = true;
                return true;
            }
        }

        void startbenchmark(bool validate, bool materials, int edgecomparisonlayout)
        {
            if(run.program.name || benchmarkbusy() || mainmenu || !camera1 || !supported() || !profiling::timestampsupported() ||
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
            if(materials)
            {
                GLint bindings = 0;
                glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &bindings);
                if(!ready() || !hasext("GL_ARB_bindless_texture") || !hasext("GL_NV_gpu_shader5") ||
                   bindings <= REFLECTION_HANDLE_BINDING || blocks < BUFFER_COUNT + 4)
                {
                    conoutf(CON_WARN, "Ray tracing material validation requires a published scene and bindless reflection support");
                    return;
                }
            }
            std::vector<Ray> rays = makerays();
            if(requestbenchmark(rays, validate, materials, edgecomparisonlayout))
                conoutf("Queued ray tracing %s", materials ? "material validation" : (validate ? "CPU/GPU validation" : "GPU benchmark"));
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
            if(scene.comparematerials && (!preparereflectionmaterials() || !preparebindlessmaterials()))
            {
                conoutf(CON_WARN, "Could not prepare bindless materials for ray tracing validation");
                return;
            }
            const char *materialdefines = scene.comparematerials ?
                "#extension GL_ARB_bindless_texture : require\n#extension GL_NV_gpu_shader5 : require\n"
                "#define RT_MATERIALS\n#define RT_REFLECTION_MATERIAL\n#define RT_REFLECTION_BINDLESS\n#define RT_VALIDATE_ACCEPTANCE\n" : "";
            run.edgecomparisonlayout = scene.edgecomparisonlayout;
            if(!compile(run.program, source, materialdefines, false) ||
               (run.edgecomparisonlayout >= 0 && !compile(run.legacy, source, materialdefines, true)))
            {
                cancelbenchmark();
                return;
            }
            run.validate = scene.validate;
            run.materials = scene.comparematerials;
            run.materialsrevision = materialgeneration();
            run.materialtime = lastmillis;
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
            if(run.edgecomparisonlayout >= 0) conoutf("RT triangle representation comparison using %s", layouts[run.edgecomparisonlayout]);
            size_t referencebytes = 0;
            loopi(LAYOUT_COUNT)
            {
                const LayoutData &data = scene.layouts[sceneformat(i)];
                conoutf("RT %s, %u nodes, conversion %.2f ms, pack and upload submission %.2f ms, scene %.2f MiB, triangle SSBO %.2f MiB",
                        variant(i), data.nodes, data.conversionms, times[i], run.scenes[i].bytes/(1024.0*1024.0),
                        run.scenes[i].trianglebytes/(1024.0*1024.0));
                if(sceneformat(i) == CWBVH)
                {
                    referencebytes = (data.words[3] - data.words[2])*sizeof(uint);
                    for(const auto &model : scene.benchmarkmeshes)
                    {
                        const auto &words = model->geometry.layouts[CWBVH].words;
                        referencebytes += (words[3] - words[2])*sizeof(uint);
                    }
                }
            }
            if(referencebytes) conoutf("RT TinyBVH triangle stream %.2f MiB per CWBVH scene", referencebytes/(1024.0*1024.0));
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
            if(!run.program.name) return;
            if(run.materials && (run.materialsrevision != materialgeneration() || !preparebindlessmaterials()))
            {
                conoutf(CON_WARN, "Ray tracing material validation stopped because its material table changed");
                cancelbenchmark();
                return;
            }
            if(run.uploadpending)
            {
                if(!profiling::queryready(run.uploadqueries[2*LAYOUT_COUNT - 1])) return;
                loopi(LAYOUT_COUNT)
                {
                    uint64_t start = profiling::queryresult(run.uploadqueries[2*i]);
                    uint64_t finish = profiling::queryresult(run.uploadqueries[2*i + 1]);
                    if(finish >= start) conoutf("RT %s GPU upload interval %.3f ms", variant(i), double(finish - start)*1e-6);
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
            if(++run.slot < LAYOUT_COUNT) return;
            if(run.edgecomparisonlayout >= 0)
                conoutf("RT triangle representation comparison complete, %u vertex/edge disagreements", run.layoutmismatches);
            else if(run.materials)
                conoutf("RT material validation complete, %u layout disagreements, %u legacy acceptance disagreements, "
                        "%u cutout accepts and %u rejections",
                        run.layoutmismatches, run.acceptancemismatches, run.cutoutaccepted, run.cutoutrejected);
            else if(run.validate)
                conoutf("RT validation complete, %u binary/CWBVH and %u CPU/GPU disagreements", run.layoutmismatches, run.cpumismatches);
            else conoutf("RT benchmark complete, %u binary/CWBVH disagreements", run.layoutmismatches);
            if(run.tiedprimitives) conoutf("RT comparisons selected different primitives at %u equal-distance hits", run.tiedprimitives);
            cancelbenchmark();
        }

        void cancelbenchmark()
        {
            if(!run.program.name) return;
            if(run.program.name) glDeleteProgram_(run.program.name);
            if(run.legacy.name) glDeleteProgram_(run.legacy.name);
            glDeleteBuffers_(2, run.buffers);
            glDeleteQueries_(2*SAMPLES + 1, run.queries);
            glDeleteQueries_(2*LAYOUT_COUNT, run.uploadqueries);
            release(run.scenes[CWBVH]);
            release(run.scenes[BINARY]);
            run = {};
        }

        ICOMMAND(rtbenchmark, "", (), startbenchmark(false));
        ICOMMAND(rtvalidate, "", (), startbenchmark(true));
        ICOMMAND(rtvalidatematerials, "", (), startbenchmark(true, true));
        ICOMMAND(rtbenchmarkedges, "i", (int *layout), startbenchmark(false, false, clamp(*layout, int(BINARY), int(CWBVH))));
        ICOMMAND(rtvalidateedges, "ii", (int *layout, int *materials),
                 startbenchmark(true, *materials != 0, clamp(*layout, int(BINARY), int(CWBVH))));
    }
}

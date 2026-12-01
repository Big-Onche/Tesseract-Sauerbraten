#include "../engine/engine.h"
#include "particles.h"

#include <stddef.h>
#include <cmath>

namespace renderer
{
    namespace particles
    {
        static_assert(alignof(GPUParticle) == 16 && sizeof(GPUParticle) == 64, "Invalid std430 particle stride");
        static_assert(offsetof(GPUParticle, position) == 0 && offsetof(GPUParticle, age) == 12, "Invalid particle position or age offset");
        static_assert(offsetof(GPUParticle, velocity) == 16 && offsetof(GPUParticle, lifetime) == 28, "Invalid velocity or lifetime offset");
        static_assert(offsetof(GPUParticle, color) == 32, "Invalid particle color offset");
        static_assert(offsetof(GPUParticle, size) == 48 && offsetof(GPUParticle, rotation) == 52, "Invalid size or rotation offset");
        static_assert(offsetof(GPUParticle, material) == 56 && offsetof(GPUParticle, flags) == 60, "Invalid material or flags offset");

        enum Buffer { POOL, ALIVE_A, ALIVE_B, DEAD, COUNTERS, REQUESTS, DISPATCH, ALPHA, ADDITIVE, DRAW, NUM_BUFFERS };
        // The extra binding points are reused by different passes.
        enum { POOL_BINDING, SOURCE_BINDING, DEST_BINDING, DEAD_BINDING, COUNTER_BINDING, EXTRA_BINDING, SECOND_EXTRA_BINDING, NUM_BINDINGS };
        enum { MIN_CAPACITY = 1024, MAX_WORKGROUP_SIZE = 256, MAX_REQUESTS = 256 };

        struct PoolCounters
        {
            uint32_t alive[2], dead, batches[2];
        };

        struct alignas(16) QueuedEmission
        {
            EmissionRequest request;
            uint32_t end, padding;
        };

        struct DispatchCommand
        {
            uint32_t x, y, z, padding;
        };

        struct DrawCommand
        {
            uint32_t count, instancecount, first, baseinstance;
        };

        static_assert(sizeof(PoolCounters) == 20 && offsetof(PoolCounters, dead) == 8 && offsetof(PoolCounters, batches) == 12,
                      "Invalid std430 counter layout");
        static_assert(sizeof(QueuedEmission) == 96 && offsetof(QueuedEmission, end) == 88, "Invalid std430 emission stride");
        static_assert(offsetof(EmissionRequest, radius) == 12 && offsetof(EmissionRequest, velocity) == 16 &&
                      offsetof(EmissionRequest, velocityrandomness) == 28 && offsetof(EmissionRequest, color) == 32, "Invalid emission vectors");
        static_assert(offsetof(EmissionRequest, minlifetime) == 48 && offsetof(EmissionRequest, maxlifetime) == 52 &&
                      offsetof(EmissionRequest, minsize) == 56 && offsetof(EmissionRequest, maxsize) == 60 &&
                      offsetof(EmissionRequest, rotation) == 64 && offsetof(EmissionRequest, rotationrandomness) == 68 &&
                      offsetof(EmissionRequest, material) == 72 && offsetof(EmissionRequest, flags) == 76 &&
                      offsetof(EmissionRequest, seed) == 80 && offsetof(EmissionRequest, count) == 84, "Invalid emission parameters");
        static_assert(sizeof(DispatchCommand) == 16 && offsetof(DispatchCommand, z) == 8, "Invalid indirect dispatch layout");
        static_assert(sizeof(DrawCommand) == 16 && offsetof(DrawCommand, instancecount) == 4 && offsetof(DrawCommand, baseinstance) == 12,
                      "Invalid indirect draw layout");

        struct Limits
        {
            GLint64EXT blocksize;
            GLint bindings, computeblocks, vertexblocks, groups, workgroupsize, capacity;
        };

        enum { INITIALIZE, SPAWN, PREPARE, SIMULATE, DRAW_COMMANDS, NUM_KERNELS };
        static const char * const sourcenames[] = { "shared", "initialize", "emit", "prepare", "simulate", "drawcommands", "vertex", "fragment" };
        enum { SHARED_SOURCE = 0, FIRST_KERNEL_SOURCE, VERTEX_SOURCE = FIRST_KERNEL_SOURCE + NUM_KERNELS, FRAGMENT_SOURCE, NUM_SOURCES };
        static_assert(sizeof(sourcenames) / sizeof(sourcenames[0]) == NUM_SOURCES, "Invalid particle shader stage list");
        static char *sources[NUM_SOURCES] = {};
        static GLuint buffers[NUM_BUFFERS] = {}, kernels[NUM_KERNELS] = {}, drawprogram = 0, vao = 0;
        static struct
        {
            GLint poolcapacity, spawnside, requestcount, requestedparticles, prepareside, maxdispatchgroups, simulateside, deltatime;
            GLint viewprojection, right, up, ldrscale;
        } uniforms;
        static Texture *textures[NUM_MATERIALS] = {};
        static const char * const texturenames[NUM_MATERIALS] = { "<grey>packages/particles/smoke.png", "packages/particles/spark.png" };
        static QueuedEmission requests[MAX_REQUESTS] = {};
        static int capacity = 0, workgroupsize = 0, maxdispatchgroups = 0, aliveside = 0, numrequests = 0;
        static uint32_t requestedparticles = 0;
        static bool shadersready = false, submitted = false;

        static void report();
        VARFP(gpuparticles, 0, 0, 1, reinitialize());
        VARFP(gpuparticlesmax, MIN_CAPACITY, 262144, 4194304, { if(gpuparticles) reinitialize(); });
        VARFP(gpuparticlesdebug, 0, 0, 1, { if(gpuparticlesdebug && shadersready) report(); });

        static void gpuparticleshader(char *name, char *source)
        {
            loopi(NUM_SOURCES) if(!strcmp(name, sourcenames[i]))
            {
                DELETEA(sources[i]);
                sources[i] = newstring(source);
                if(shadersready && gpuparticles) reinitialize();
                return;
            }
            conoutf(CON_WARN, "[GPU Particles] Unknown shader stage %s", name);
        }
        COMMAND(gpuparticleshader, "ss");

        static Limits querylimits()
        {
            Limits limits = {};
            if(!shadersready || !glcomputeversion || !hasSSBO || !glMemoryBarrier_ || !glDispatchComputeIndirect_ || !glDrawArraysIndirect_ ||
               !glBindBufferBase_ || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64v_ || !glGetInteger64i_v_ ||
               !glGenVertexArrays_ || !glBindVertexArray_ || !glDeleteVertexArrays_ || !glEnablei_ || !glDisablei_ ||
               !glBlendFuncSeparatei_ || !glBlendEquationSeparatei_) return limits;

            GLint groupx = 0, invocations = 0;
            glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &groupx);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &limits.groups);
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &limits.bindings);
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &limits.computeblocks);
            glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &limits.vertexblocks);
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limits.blocksize);

            limits.workgroupsize = min(int(MAX_WORKGROUP_SIZE), min(groupx, invocations));
            if(limits.bindings < NUM_BINDINGS || limits.computeblocks < NUM_BINDINGS || limits.vertexblocks < 3 ||
               limits.blocksize < GLint64EXT(sizeof(requests)) ||
               limits.workgroupsize <= 0 || limits.groups <= 0) return limits;

            GLint64EXT slots = min(limits.blocksize / GLint64EXT(sizeof(GPUParticle)), GLint64EXT(limits.groups) * limits.workgroupsize);
            limits.capacity = int(min(GLint64EXT(gpuparticlesmax), slots));
            return limits;
        }

        bool supported()
        {
            return querylimits().capacity >= MIN_CAPACITY;
        }

        bool initialized()
        {
            return capacity > 0;
        }

        static void report()
        {
            const Limits limits = querylimits();
            conoutf(CON_INIT, "[GPU Particles] Requested: %s, active: %s",
                    gpuparticles ? "GPU" : "legacy", initialized() ? "GPU and legacy" : "legacy");
            conoutf(CON_INIT, "[GPU Particles] Compatible: %s, compute: %s, SSBO/32-bit atomics: %s, memory barrier: %s",
                    limits.capacity >= MIN_CAPACITY ? "yes" : "no", glcomputeversion ? "yes" : "no", hasSSBO ? "yes" : "no",
                    glMemoryBarrier_ ? "yes" : "no");
            conoutf(CON_INIT, "[GPU Particles] SSBO bindings: %d, compute blocks: %d, vertex blocks: %d, max block: %lld bytes, max X groups: %d",
                    limits.bindings, limits.computeblocks, limits.vertexblocks, static_cast<long long>(limits.blocksize), limits.groups);
            if(!initialized()) return;

            int poolbytes = capacity * sizeof(GPUParticle), indexbytes = capacity * sizeof(uint32_t), counterbytes = sizeof(PoolCounters);
            conoutf(CON_INIT, "[GPU Particles] Capacity: %d (requested %d), stride: %d bytes, workgroup: %d",
                    capacity, gpuparticlesmax, int(sizeof(GPUParticle)), workgroupsize);
            int commandbytes = sizeof(DispatchCommand) + 2 * sizeof(DrawCommand), requestbytes = sizeof(requests);
            double total = poolbytes + 5 * indexbytes + counterbytes + commandbytes + requestbytes;
            conoutf(CON_INIT, "[GPU Particles] Bytes: pool %d, each of 5 lists %d, counters %d, requests %d, commands %d. Total: %.2f MiB",
                    poolbytes, indexbytes, counterbytes, requestbytes, commandbytes, total / (1024.0 * 1024.0));
        }

        static void clearpending()
        {
            numrequests = 0;
            requestedparticles = 0;
        }

        static void releasepool()
        {
            loopi(NUM_BUFFERS) if(buffers[i]) { glDeleteBuffers_(NUM_BUFFERS, buffers); break; }
            loopi(NUM_BUFFERS) buffers[i] = 0;
            loopi(NUM_KERNELS)
            {
                if(kernels[i]) glDeleteProgram_(kernels[i]);
                kernels[i] = 0;
            }
            if(drawprogram) glDeleteProgram_(drawprogram);
            if(vao) glDeleteVertexArrays_(1, &vao);
            drawprogram = vao = 0;
            loopi(NUM_MATERIALS) textures[i] = NULL;
            capacity = workgroupsize = maxdispatchgroups = aliveside = 0;
            clearpending();
            submitted = false;
        }

        void cleanup()
        {
            shadersready = false;
            releasepool();
            loopi(NUM_SOURCES) { DELETEA(sources[i]); }
        }

        static bool fail(const char *reason)
        {
            releasepool();
            conoutf(CON_WARN, "[GPU Particles] %s. Using legacy particles.", reason);
            if(gpuparticlesdebug) report();
            return false;
        }

        static void clearerrors()
        {
            // This runs only on pool lifecycle transitions. Keep unrelated errors out of allocation and dispatch checks.
            loopi(16)
            {
                GLenum error = glGetError();
                if(error == GL_NO_ERROR) break;
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
        }

        static bool checkerror(const char *operation)
        {
            GLenum error = glGetError();
            if(error == GL_NO_ERROR) return true;
            conoutf(CON_ERROR, "[GPU Particles] %s failed (OpenGL error 0x%X)", operation, unsigned(error));
            return false;
        }

        static bool allocate(int slots)
        {
            const GLsizeiptr indexbytes = GLsizeiptr(slots) * sizeof(uint32_t);
            GLsizeiptr sizes[NUM_BUFFERS];
            sizes[POOL] = GLsizeiptr(slots) * sizeof(GPUParticle);
            sizes[ALIVE_A] = sizes[ALIVE_B] = sizes[DEAD] = sizes[ALPHA] = sizes[ADDITIVE] = indexbytes;
            sizes[COUNTERS] = sizeof(PoolCounters);
            sizes[REQUESTS] = sizeof(requests);
            sizes[DISPATCH] = sizeof(DispatchCommand);
            sizes[DRAW] = 2 * sizeof(DrawCommand);
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            glGenBuffers_(NUM_BUFFERS, buffers);
            bool success = checkerror("Buffer creation");
            for(int i = 0; success && i < NUM_BUFFERS; ++i)
            {
                if(!buffers[i]) { success = false; break; }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizes[i], NULL, i == REQUESTS ? GL_DYNAMIC_DRAW : GL_DYNAMIC_COPY);
                success = checkerror("SSBO allocation");
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            return success;
        }

        struct ProgramBindings
        {
            struct Binding
            {
                GLint name;
                GLint64EXT offset, size;
            } previous[NUM_BINDINGS] = {};
            GLint program = 0, generic = 0;
            int count;

            explicit ProgramBindings(int count) : count(count)
            {
                glGetIntegerv(GL_CURRENT_PROGRAM, &program);
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                loopi(count)
                {
                    Binding &slot = previous[i];
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, i, &slot.name);
                    if(slot.name)
                    {
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, i, &slot.offset);
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, i, &slot.size);
                    }
                }
            }

            ~ProgramBindings()
            {
                loopi(count)
                {
                    const Binding &slot = previous[i];
                    if(slot.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name), GLintptr(slot.offset), GLsizeiptr(slot.size));
                    else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name));
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
                glUseProgram_(GLuint(program)); // Keep the engine's Shader::lastshader valid.
            }
        };

        static void bindbuffer(int binding, Buffer buffer)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, buffers[buffer]);
        }

        static GLuint groupcount(uint32_t count)
        {
            return (count + workgroupsize - 1) / workgroupsize;
        }

        static bool resetpool(int slots)
        {
            {
                ProgramBindings previous(NUM_BINDINGS);
                if(!checkerror("Saving GL bindings")) return false;
                glUseProgram_(kernels[INITIALIZE]);
                glUniform1i_(uniforms.poolcapacity, slots);
                bindbuffer(POOL_BINDING, POOL);
                bindbuffer(SOURCE_BINDING, ALIVE_A);
                bindbuffer(DEST_BINDING, ALIVE_B);
                bindbuffer(DEAD_BINDING, DEAD);
                bindbuffer(COUNTER_BINDING, COUNTERS);
                bindbuffer(EXTRA_BINDING, DISPATCH);
                bindbuffer(SECOND_EXTRA_BINDING, DRAW);
                if(!checkerror("Binding the initialization kernel")) return false;
                glDispatchCompute_(groupcount(slots), 1, 1);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
                if(!checkerror("Initializing the particle pool")) return false;
            }

            aliveside = 0;
            clearpending();
            submitted = false;
            return checkerror("Restoring GL bindings");
        }

        static bool compileprograms()
        {
            loopi(NUM_SOURCES) if(!sources[i] || !sources[i][0])
            {
                conoutf(CON_ERROR, "[GPU Particles] Missing shader stage %s", sourcenames[i]);
                return false;
            }

            const char *computeversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            defformatstring(defines, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n#define GPU_PARTICLE_ADDITIVE_MATERIAL %d\n",
                            workgroupsize, int(MATERIAL_SPARK));
            loopi(NUM_KERNELS)
            {
                int source = FIRST_KERNEL_SOURCE + i;
                const char *parts[] = { computeversion, defines, sources[SHARED_SOURCE], sources[source] };
                kernels[i] = compilecomputeprogram(sourcenames[source], parts, sizeof(parts) / sizeof(parts[0]));
                if(!kernels[i]) return false;
            }

            const char *vertexversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            const char *vertex[] = { vertexversion, sources[SHARED_SOURCE], sources[VERTEX_SOURCE] };
            const char *fragment[] = { glcomputeversion >= 430 ? "#version 430\n" : "#version 420\n", sources[FRAGMENT_SOURCE] };
            drawprogram = compilerawgraphicsprogram("gpuparticle_billboards", vertex, sizeof(vertex) / sizeof(vertex[0]),
                                                    fragment, sizeof(fragment) / sizeof(fragment[0]));
            if(!drawprogram) return false;

            const struct
            {
                GLuint program;
                const char *name;
                GLint &location;
            } parameters[] =
            {
                { kernels[INITIALIZE], "poolCapacity", uniforms.poolcapacity },
                { kernels[SPAWN], "aliveSide", uniforms.spawnside },
                { kernels[SPAWN], "requestCount", uniforms.requestcount },
                { kernels[SPAWN], "requestedParticles", uniforms.requestedparticles },
                { kernels[PREPARE], "aliveSide", uniforms.prepareside },
                { kernels[PREPARE], "maxDispatchGroups", uniforms.maxdispatchgroups },
                { kernels[SIMULATE], "aliveSide", uniforms.simulateside },
                { kernels[SIMULATE], "deltaTime", uniforms.deltatime },
                { drawprogram, "particleViewProjection", uniforms.viewprojection },
                { drawprogram, "particleRight", uniforms.right },
                { drawprogram, "particleUp", uniforms.up },
                { drawprogram, "particleLdrScale", uniforms.ldrscale }
            };
            for(const auto &parameter : parameters)
            {
                parameter.location = glGetUniformLocation_(parameter.program, parameter.name);
                if(parameter.location >= 0) continue;
                conoutf(CON_ERROR, "[GPU Particles] Missing shader uniform %s", parameter.name);
                return false;
            }
            return true;
        }

        static bool loadmaterialtextures()
        {
            GLint binding = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
            bool success = true;
            loopi(NUM_MATERIALS)
            {
                Texture *texture = textureload(texturenames[i], 3);
                if(!texture || texture == notexture || (!texture->id && !reloadtexture(*texture)) || !texture->id)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Could not load %s", texturenames[i]);
                    success = false;
                    break;
                }
                textures[i] = texture;
            }
            glBindTexture(GL_TEXTURE_2D, GLuint(binding));
            return success;
        }

        bool initialize()
        {
            if(!shadersready || !gpuparticles) return false;
            if(initialized()) return true;

            clearerrors();
            const Limits limits = querylimits();
            if(!checkerror("Querying compute/SSBO limits") || limits.capacity < MIN_CAPACITY)
                return fail("Compute, indirect drawing, or SSBO requirements unmet");

            workgroupsize = limits.workgroupsize;
            maxdispatchgroups = limits.groups;
            if(!compileprograms()) return fail("Could not compile or link the particle shaders");
            glGenVertexArrays_(1, &vao);
            if(!checkerror("Creating the billboard VAO") || !vao) return fail("Could not create the billboard VAO");
            if(!loadmaterialtextures()) return fail("Could not load a billboard texture");
            if(!allocate(limits.capacity)) return fail("Could not allocate the particle pool");
            if(!resetpool(limits.capacity)) return fail("Could not initialize the particle pool");

            capacity = limits.capacity;
            if(gpuparticlesdebug) report();
            return true;
        }

        void reset()
        {
            if(!initialized()) return;
            clearerrors();
            if(!resetpool(capacity)) fail("Could not reset the particle pool");
        }

        bool emit(const EmissionRequest &request)
        {
            if(!initialized() || !request.count || request.material >= NUM_MATERIALS ||
               numrequests >= MAX_REQUESTS || requestedparticles >= uint32_t(capacity)) return false;
            if(!std::isfinite(request.radius) || request.radius < 0 || !std::isfinite(request.velocityrandomness) ||
               request.velocityrandomness < 0 || !std::isfinite(request.rotation) || !std::isfinite(request.rotationrandomness) ||
               request.rotationrandomness < 0 || !std::isfinite(request.minlifetime) || !std::isfinite(request.maxlifetime) ||
               request.minlifetime <= 0 || request.maxlifetime < request.minlifetime || !std::isfinite(request.minsize) ||
               !std::isfinite(request.maxsize) || request.minsize <= 0 || request.maxsize < request.minsize) return false;
            loopi(3) if(!std::isfinite(request.origin[i]) || !std::isfinite(request.velocity[i])) return false;
            loopi(4) if(!std::isfinite(request.color[i])) return false;

            QueuedEmission &queued = requests[numrequests++];
            queued.request = request;
            queued.request.count = min(request.count, uint32_t(capacity) - requestedparticles);
            requestedparticles += queued.request.count;
            queued.end = requestedparticles;
            return true;
        }

        void update(float seconds)
        {
            if(!initialized() || (!numrequests && (!submitted || seconds <= 0))) return;
            ProgramBindings previous(NUM_BINDINGS);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside));
            bindbuffer(DEST_BINDING, Buffer(ALIVE_A + (1 - aliveside)));
            bindbuffer(DEAD_BINDING, DEAD);
            bindbuffer(COUNTER_BINDING, COUNTERS);

            if(numrequests)
            {
                bindbuffer(EXTRA_BINDING, REQUESTS);
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, numrequests * sizeof(QueuedEmission), requests);
                glUseProgram_(kernels[SPAWN]);
                glUniform1i_(uniforms.spawnside, aliveside);
                glUniform1i_(uniforms.requestcount, numrequests);
                glUniform1i_(uniforms.requestedparticles, requestedparticles);
                glDispatchCompute_(groupcount(requestedparticles), 1, 1);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                clearpending();
                submitted = true;
            }

            bindbuffer(EXTRA_BINDING, DISPATCH);
            glUseProgram_(kernels[PREPARE]);
            glUniform1i_(uniforms.prepareside, aliveside);
            glUniform1i_(uniforms.maxdispatchgroups, maxdispatchgroups);
            glDispatchCompute_(1, 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            GLint dispatchbinding = 0;
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &dispatchbinding);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[DISPATCH]);
            bindbuffer(EXTRA_BINDING, ALPHA);
            bindbuffer(SECOND_EXTRA_BINDING, ADDITIVE);
            glUseProgram_(kernels[SIMULATE]);
            glUniform1i_(uniforms.simulateside, aliveside);
            glUniform1f_(uniforms.deltatime, max(seconds, 0.0f));
            glDispatchComputeIndirect_(0);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, GLuint(dispatchbinding));
            aliveside = 1 - aliveside;

            bindbuffer(EXTRA_BINDING, DRAW);
            glUseProgram_(kernels[DRAW_COMMANDS]);
            glDispatchCompute_(1, 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
        }

        void render()
        {
            if(!initialized() || !submitted || !textures[MATERIAL_SMOKE]->id || !textures[MATERIAL_SPARK]->id) return;

            ProgramBindings previous(DEST_BINDING + 1);
            GLint previousvao = 0, drawbinding = 0, textureunit = 0, texturebinding = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousvao);
            glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &drawbinding);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &textureunit);
            glActiveTexture_(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texturebinding);

            GLboolean depthwrite = GL_TRUE;
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
            bool depthtest = glIsEnabled(GL_DEPTH_TEST), cull = glIsEnabled(GL_CULL_FACE), blend = glIsEnabled(GL_BLEND);
            GLint srcrgb = 0, dstrgb = 0, srcalpha = 0, dstalpha = 0, eqrgb = 0, eqalpha = 0;
            glGetIntegerv(GL_BLEND_SRC_RGB, &srcrgb);
            glGetIntegerv(GL_BLEND_DST_RGB, &dstrgb);
            glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcalpha);
            glGetIntegerv(GL_BLEND_DST_ALPHA, &dstalpha);
            glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqrgb);
            glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqalpha);

            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);
            glEnablei_(GL_BLEND, 0);
            glBlendEquationSeparatei_(0, GL_FUNC_ADD, GL_FUNC_ADD);
            glUseProgram_(drawprogram);
            glUniformMatrix4fv_(uniforms.viewprojection, 1, GL_FALSE, camprojmatrix.a.v);
            glUniform3f_(uniforms.right, camright.x, camright.y, camright.z);
            glUniform3f_(uniforms.up, camup.x, camup.y, camup.z);
            glUniform1f_(uniforms.ldrscale, ldrscale);
            glBindVertexArray_(vao);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffers[DRAW]);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside));

            bindbuffer(DEST_BINDING, ALPHA);
            glBindTexture(GL_TEXTURE_2D, textures[MATERIAL_SMOKE]->id);
            glBlendFuncSeparatei_(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glDrawArraysIndirect_(GL_TRIANGLES, NULL);

            bindbuffer(DEST_BINDING, ADDITIVE);
            glBindTexture(GL_TEXTURE_2D, textures[MATERIAL_SPARK]->id);
            glBlendFuncSeparatei_(0, GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);
            glDrawArraysIndirect_(GL_TRIANGLES, reinterpret_cast<const void *>(sizeof(DrawCommand)));

            glBlendFuncSeparatei_(0, srcrgb, dstrgb, srcalpha, dstalpha);
            glBlendEquationSeparatei_(0, eqrgb, eqalpha);
            if(!blend) glDisablei_(GL_BLEND, 0);
            if(cull) glEnable(GL_CULL_FACE);
            if(!depthtest) glDisable(GL_DEPTH_TEST);
            glDepthMask(depthwrite);
            glBindVertexArray_(GLuint(previousvao));
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, GLuint(drawbinding));
            glBindTexture(GL_TEXTURE_2D, GLuint(texturebinding));
            glActiveTexture_(GLenum(textureunit));
        }

        static void gpuparticlestest(int *count)
        {
            if(!initialized() || !player)
            {
                conoutf(CON_WARN, "[GPU Particles] Enable gpuparticles on supported hardware and load a map first.");
                return;
            }
            int remaining = min(clamp(*count, 0, capacity), capacity - int(requestedparticles));
            if(remaining <= 0) return;

            vec forward;
            vecfromyawpitch(player->yaw, player->pitch, 1, 0, forward);
            vec origin = vec(player->o).add(vec(forward).mul(16.0f));
            static uint32_t seed = 0;
            EmissionRequest request = {};
            request.origin[0] = origin.x;
            request.origin[1] = origin.y;
            request.origin[2] = origin.z;
            request.radius = 6.0f;
            request.velocity[2] = 6.0f;
            request.velocityrandomness = 14.0f;
            request.minlifetime = 0.5f;
            request.maxlifetime = 2.5f;
            request.minsize = 0.25f;
            request.maxsize = 1.0f;
            request.rotationrandomness = 3.14159265f;
            request.material = MATERIAL_SMOKE;
            request.color[0] = 0.7f;
            request.color[1] = 0.8f;
            request.color[2] = 1.0f;
            request.color[3] = 0.35f;
            request.seed = ++seed;
            request.count = remaining - remaining / 2;
            if(!emit(request)) return;

            if(remaining < 2) return;
            request.material = MATERIAL_SPARK;
            request.color[0] = 2.0f;
            request.color[1] = 1.0f;
            request.color[2] = 0.3f;
            request.color[3] = 0.65f;
            request.seed = ++seed;
            request.count = remaining / 2;
            emit(request);
        }
        COMMAND(gpuparticlestest, "i");

        ICOMMAND(gpuparticlesclear, "", (), reset());

        void reinitialize()
        {
            if(!shadersready) return;
            releasepool();
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }

        void onshadersloaded()
        {
            shadersready = true;
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }
    }
}

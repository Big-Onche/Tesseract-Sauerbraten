#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        namespace detail
        {
            struct alignas(16) GPUTrailSample
            {
                float position[3], time;
            };

            struct alignas(16) GPUTrailMetadata
            {
                uint32_t owner[4], ring[4];
                float color[4], start[4], end[4], visible[2];
                uint32_t freeindex, padding;
            };

            struct alignas(16) GPUTrailDrawHeader
            {
                DrawCommand batches[END_BATCHES];
                DispatchCommand dispatch;
                uint32_t counts[END_BATCHES], stats[4], segments[4];
            };

            static_assert(sizeof(GPUTrailSample) == 16 && sizeof(GPUTrailMetadata) == 96 &&
                          sizeof(GPUTrailDrawHeader) == 1968, "Invalid std430 trail layout");

            static int capacity = 0;
            static bool hadtrails = false;
            static double latesttrail = 0;
            static double visibleuntil[END_BATCHES] = {};

            static int trailreferences()
            {
                return gpuparticletrailsegments + 2;
            }

            void configuretrails(const Limits &limits)
            {
                capacity = 0;
                if(!gpuparticletrails) return;
                int computeblocks = worldcollisionsavailable() ? TRAIL_BINDINGS : NUM_BINDINGS + 1;
                if(limits.bindings < TRAIL_BINDINGS || limits.vertexblocks < 6 || limits.computeblocks < computeblocks)
                {
                    conoutf(CON_WARN, "[GPU Particles] Trails need %d SSBO bindings, %d compute blocks and 6 vertex blocks (driver %d/%d/%d)",
                            TRAIL_BINDINGS, computeblocks, limits.bindings, limits.computeblocks, limits.vertexblocks);
                    return;
                }
                const GLint64EXT historystride = sizeof(GPUTrailMetadata) + sizeof(GPUTrailSample)*(gpuparticletrailsegments + 1);
                const GLint64EXT drawheader = sizeof(GPUTrailDrawHeader);
                GLint64EXT slots = min((limits.blocksize - 16)/historystride,
                                       (limits.blocksize - drawheader)/(trailreferences()*GLint64EXT(sizeof(uint32_t))));
                slots = min(slots, GLint64EXT(limits.groups)*limits.workgroupsize/trailreferences());
                capacity = int(clamp(slots, GLint64EXT(0), GLint64EXT(gpuparticletrailsmax)));
            }

            void disabletrails()
            {
                capacity = 0;
            }

            bool trailsavailable()
            {
                return capacity > 0;
            }

            int trailcapacity()
            {
                return capacity;
            }

            GLsizeiptr trailbuffersize(Buffer buffer)
            {
                if(!capacity) return 0;
                GLsizeiptr references = GLsizeiptr(capacity)*trailreferences()*sizeof(uint32_t);
                switch(buffer)
                {
                    case TRAIL_HISTORY:
                        return 16 + GLsizeiptr(capacity)*(sizeof(GPUTrailMetadata) + sizeof(GPUTrailSample)*(gpuparticletrailsegments + 1));
                    case TRAIL_DRAW: return sizeof(GPUTrailDrawHeader) + references;
                    case TRAIL_SORTED: return references;
                    default: return 0;
                }
            }

            int trailmaterial(const GPUEmitter &emitter, int fallback)
            {
                int id = emitter.trailmaterial == UINT32_MAX ? fallback : int(emitter.trailmaterial);
                const GPUMaterial &material = currentdefinitions().materials[id].gpu;
                return material.blend == BLEND_MULTIPLY || material.lighting > LIGHT_EMISSIVE || material.distortiononly ? -1 : id;
            }

            void resettraillifetimes()
            {
                memset(visibleuntil, 0, sizeof(visibleuntil));
                latesttrail = 0;
                hadtrails = false;
            }

            void extendtraillifetime(int batch, double until)
            {
                visibleuntil[batch] = max(visibleuntil[batch], until);
                latesttrail = max(latesttrail, until);
            }

            bool traildrawable(int batch)
            {
                return trailsavailable() && visibleuntil[batch] >= particlesimulationtime() && visibleuntil[batch] > 0;
            }

            void resettrails()
            {
                if(!trailsavailable()) return;
                ProgramBindings previous(TRAIL_BINDINGS);
                bindbuffer(TRAIL_BINDING, TRAIL_HISTORY);
                bindbuffer(EXTRA_BINDING, TRAIL_DRAW);
                const ShaderPrograms &programs = shaderprograms();
                glUseProgram_(programs.kernels[TRAIL_RESET]);
                glUniform1i_(programs.trailreset, 1);
                glDispatchCompute_(groupcount(max(capacity, int(END_BATCHES))), 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            }

            void updatetrails()
            {
                ProfileGPU profile(PROFILE_TRAIL_PREPARE);
                bool wasactive = hadtrails;
                hadtrails = latesttrail > particlesimulationtime();
                if(!hadtrails && !wasactive) return;
                const ShaderPrograms &programs = shaderprograms();
                bindbuffer(EXTRA_BINDING, TRAIL_DRAW);
                bindbuffer(DEST_BINDING, TRAIL_SORTED);
                glUseProgram_(programs.kernels[TRAIL_RESET]);
                glUniform1i_(programs.trailreset, 0);
                glDispatchCompute_(groupcount(END_BATCHES), 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                glUseProgram_(programs.kernels[TRAIL_COLLECT]);
                glUniform1f_(programs.trailcollectclock, particlesimulationtime());
                glUniform1i_(programs.trailcollectdebug, gpuparticletrailsdebug);
                glDispatchCompute_(groupcount(capacity), 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                glUseProgram_(programs.kernels[TRAIL_PREFIX]);
                glDispatchCompute_(1, 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
                glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffernames()[TRAIL_DRAW]);
                glUseProgram_(programs.kernels[TRAIL_SCATTER]);
                glDispatchComputeIndirect_(offsetof(GPUTrailDrawHeader, dispatch));
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            }
        }
    }
}

#include "../../engine/engine.h"
#include "particles.h"

extern int maxparticles, fewparticles;

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        void detail::sortbatches()
        {
            const Definitions &definitions = currentdefinitions();
            const auto &buffers = buffernames();
            const ShaderPrograms &programs = shaderprograms();
            const bool weighted = preparetransparency();
            uint32_t sortbatches[3] = {};
            if(!weighted && gpuparticleslighting && gpuparticleslightingquality) loopi(END_BATCHES)
            {
                if(!drawable(i)) continue;
                int material = batchmaterial(i, definitions);
                if(material < 0) continue;
                const GPUMaterial &m = definitions.materials[material].gpu;
                if(!m.distortiononly && m.blend == BLEND_ALPHA && lightingmode(m) >= LIGHT_DIFFUSE) sortbatches[i/32] |= 1u << (i%32);
            }
            uint32_t distortionbatches[3] = {};
            if(distortionenabled()) loopi(END_BATCHES)
                if(distortionbatch(i, definitions)) distortionbatches[i/32] |= 1u << (i%32);
            bindbuffer(EXTRA_BINDING, DRAW);
            bindbuffer(DEAD_BINDING, SORT_JOBS);
            glUseProgram_(programs.kernels[DRAW_COMMANDS]);
            glUniform1i_(programs.uniforms.legacylimit, maxparticles);
            glUniform1i_(programs.uniforms.fewlimit, min(maxparticles, fewparticles));
            glUniform3ui_(programs.uniforms.sortbatches, sortbatches[0], sortbatches[1], sortbatches[2]);
            glUniform3ui_(programs.uniforms.distortionbatches, distortionbatches[0], distortionbatches[1], distortionbatches[2]);
            {
                ProfileGPU profile(PROFILE_COMMANDS);
                glDispatchCompute_(1, 1, 1);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            }

            const int side = aliveside();
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + side));
            bindbuffer(DEST_BINDING, SORTED);
            bindbuffer(EXTRA_BINDING, KEYS);
            glUseProgram_(programs.kernels[SCATTER]);
            glUniform1i_(programs.uniforms.scatterSide, side);
            {
                ProfileGPU profile(PROFILE_SCATTER);
                glDispatchComputeIndirect_(0);
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            }
            if(sortbatches[0] || sortbatches[1] || sortbatches[2])
            {
                ProfileGPU profile(PROFILE_SORT);
                glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[SORT_JOBS]);
                glUseProgram_(programs.kernels[SORT]);
                const int capacity = poolcapacity();
                for(int run = SORT_TILE, stage = 0;; run *= 2, ++stage)
                {
                    glUniform1i_(programs.uniforms.sortstage, stage);
                    glDispatchComputeIndirect_(stage*sizeof(DispatchCommand));
                    if(profilecollecting) profilecountdispatch();
                    glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                    if(run >= capacity) break;
                }
                glUniform1i_(programs.uniforms.sortstage, SORT_FINAL_STAGE);
                glDispatchComputeIndirect_(SORT_FINAL_STAGE*sizeof(DispatchCommand));
                if(profilecollecting) profilecountdispatch();
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            }
        }
    }
}

#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"

namespace renderer
{
    namespace raytracing
    {
        void bind(const Storage &storage, int scenelocation)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, NODE_BINDING, storage.buffers[0]);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, TRIANGLE_BINDING, storage.buffers[1]);
            glUniform1ui_(scenelocation, storage.scenebase);
        }

        void dispatchindirect(unsigned int offset, int scenelocation)
        {
            bindscene(scenelocation);
            profiling::Scope profile(profiling::RT_PARTICLES);
            glDispatchComputeIndirect_(GLintptr(offset));
        }
    }
}

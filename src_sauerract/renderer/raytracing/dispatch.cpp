#include "../../engine/engine.h"
#include "internal.h"

namespace renderer
{
    namespace raytracing
    {
        void bind(const Storage &storage)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, NODE_BINDING, storage.buffers[0]);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, TRIANGLE_BINDING, storage.buffers[1]);
        }

        void dispatchindirect(unsigned int offset)
        {
            bindscene();
            glDispatchComputeIndirect_(GLintptr(offset));
        }
    }
}

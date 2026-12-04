#include "../../engine/engine.h"
#include "internal.h"

namespace renderer
{
    namespace raytracing
    {
        void bindscene()
        {
            ASSERT(ready());
            const GLuint *buffers = scenebuffers();
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, NODE_BINDING, buffers[0]);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, TRIANGLE_BINDING, buffers[1]);
        }

        void dispatchindirect(unsigned int offset)
        {
            bindscene();
            glDispatchComputeIndirect_(GLintptr(offset));
        }
    }
}

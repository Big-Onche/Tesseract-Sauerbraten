#include "../../../engine/engine.h"
#include "../gi/gi.h"
#include "worlddebug.h"

namespace renderer
{
    namespace lighting
    {
        namespace baking
        {
            WorldReceiver worldreceiver;
            bool worldreadrequested;

            VARF(giworlddebug, 0, 0, 5, gi::worlddebugchanged());
            VAR(giworldsignals, 1, 3, 3);
            VAR(giworldstatic, 0, 1, 1);
            VAR(giworldkernel, 0, 0, 1);
            VAR(giworldseed, 0, 0, INT_MAX);
            VAR(giworldsamples, 0, 8, 64);
            VAR(giworldtarget, 1, 4096, 16777216);
            FVAR(giworldgain, 0.001f, 1.0f, 4096.0f);

            namespace
            {
                PFNGLFENCESYNCPROC fencesync;
                PFNGLCLIENTWAITSYNCPROC pollsync;
                PFNGLDELETESYNCPROC deletesync;
                GLsync readfence;
                GLuint readbuffer;
                uint readsubmitted, readrevision;
                constexpr size_t readbytes = 8*sizeof(float);

                bool finitefloat(float value)
                {
                    // The client is built with finite-math optimizations.
                    uint bits;
                    memcpy(&bits, &value, sizeof(bits));
                    return (bits & 0x7f800000u) != 0x7f800000u;
                }

                bool normalise(vec &normal)
                {
                    if(!finitefloat(normal.x) || !finitefloat(normal.y) || !finitefloat(normal.z)) return false;
                    const float length = normal.magnitude();
                    if(!(length > 1e-8f) || !finitefloat(length)) return false;
                    normal.div(length);
                    return true;
                }

                void describe()
                {
                    if(!worldreceiver.selected)
                    {
                        conoutf("GI world receiver is unset. Use giworldpick or giworldset.");
                        return;
                    }
                    const vec &p = worldreceiver.position, &ng = worldreceiver.geometric, &n = worldreceiver.shading;
                    conoutf("GI world position %.9g %.9g %.9g, geometric normal %.9g %.9g %.9g, shading normal %.9g %.9g %.9g",
                            p.x, p.y, p.z, ng.x, ng.y, ng.z, n.x, n.y, n.z);
                }

                void select(const vec &position, vec normal)
                {
                    if(!finitefloat(position.x) || !finitefloat(position.y) || !finitefloat(position.z) || !normalise(normal))
                    {
                        conoutf("GI world receiver requires a finite position and a finite nonzero normal.");
                        return;
                    }
                    worldreceiver.position = position;
                    worldreceiver.geometric = worldreceiver.shading = normal;
                    worldreceiver.selected = true;
                    ++worldreceiver.revision;
                    worldreadrequested = false;
                    describe();
                }
            }

            void clearworldreceiver()
            {
                worldreceiver.selected = worldreadrequested = false;
                ++worldreceiver.revision;
            }

            void cleanupworldread()
            {
                if(readfence) deletesync(readfence);
                if(readbuffer) glDeleteBuffers_(1, &readbuffer);
                readfence = nullptr;
                readbuffer = 0;
                worldreadrequested = false;
            }

            void finishworldread()
            {
                if(!readfence) return;
                const GLenum result = pollsync(readfence, 0, 0);
                if(result == GL_TIMEOUT_EXPIRED) return;
                deletesync(readfence);
                readfence = nullptr;
                if(readrevision != worldreceiver.revision) return;
                if(result == GL_WAIT_FAILED)
                {
                    conoutf("GI world HDR readback fence failed.");
                    return;
                }
                GLint packbuffer;
                glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packbuffer);
                glBindBuffer_(GL_PIXEL_PACK_BUFFER, readbuffer);
                const float *values = static_cast<const float *>(glMapBufferRange_(GL_PIXEL_PACK_BUFFER, 0, readbytes, GL_MAP_READ_BIT));
                if(values)
                {
                    conoutf("GI world HDR after %u submitted samples. Sky RGB %.9g %.9g %.9g (%u accepted),"
                            " indirect RGB %.9g %.9g %.9g (%u accepted)",
                            readsubmitted, values[0], values[1], values[2], uint(values[3]), values[4], values[5], values[6], uint(values[7]));
                    glUnmapBuffer_(GL_PIXEL_PACK_BUFFER);
                }
                else conoutf("GI world HDR readback mapping failed.");
                glBindBuffer_(GL_PIXEL_PACK_BUFFER, packbuffer);
            }

            void readworldresult(unsigned fbo, unsigned submitted)
            {
                if(!worldreadrequested || readfence) return;
                worldreadrequested = false;
                if(!fencesync)
                {
                    fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
                    pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
                    deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
                }
                if(!fencesync || !pollsync || !deletesync || !glMapBufferRange_ || !glUnmapBuffer_)
                {
                    conoutf("GI world asynchronous HDR readback is unavailable.");
                    return;
                }
                GLint framebuffer, packbuffer;
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &framebuffer);
                glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packbuffer);
                if(!readbuffer) glGenBuffers_(1, &readbuffer);
                if(!readbuffer) return;
                glBindBuffer_(GL_PIXEL_PACK_BUFFER, readbuffer);
                glBufferData_(GL_PIXEL_PACK_BUFFER, readbytes, nullptr, GL_STREAM_READ);
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, fbo);
                const GLenum settings[] = { GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES };
                GLint previous[sizeof(settings)/sizeof(*settings)];
                loopi(sizeof(settings)/sizeof(*settings))
                {
                    glGetIntegerv(settings[i], &previous[i]);
                    glPixelStorei(settings[i], 0);
                }
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, nullptr);
                glReadBuffer(GL_COLOR_ATTACHMENT1);
                glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, reinterpret_cast<void *>(4*sizeof(float)));
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                loopi(sizeof(settings)/sizeof(*settings)) glPixelStorei(settings[i], previous[i]);
                readsubmitted = submitted;
                readrevision = worldreceiver.revision;
                readfence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, framebuffer);
                glBindBuffer_(GL_PIXEL_PACK_BUFFER, packbuffer);
                if(!readfence) conoutf("GI world HDR readback fence creation failed.");
            }

            ICOMMAND(giworldset, "ffffff", (float *x, float *y, float *z, float *nx, float *ny, float *nz),
            {
                select(vec(*x, *y, *z), vec(*nx, *ny, *nz));
            });

            ICOMMAND(giworldshading, "fff", (float *nx, float *ny, float *nz),
            {
                vec normal(*nx, *ny, *nz);
                if(!worldreceiver.selected || !normalise(normal) || normal.dot(worldreceiver.geometric) <= 0.0f)
                    conoutf("GI world shading normal requires a selected receiver and a normal in its geometric hemisphere.");
                else
                {
                    worldreceiver.shading = normal;
                    ++worldreceiver.revision;
                    worldreadrequested = false;
                    describe();
                }
            });

            ICOMMAND(giworldpick, "", (),
            {
                if(!worldroot || !camera1) return;
                vec direction;
                vecfromyawpitch(camera1->yaw, camera1->pitch, 1, 0, direction);
                bulletimpactsurface surface = {};
                const float limit = 2.0f*worldsize;
                const float distance = tracebulletimpact(camera1->o, direction, limit, surface, false);
                if(distance < limit) select(vec(direction).mul(distance).add(camera1->o), surface.normal);
                else conoutf("GI world pick found no surface. Use giworldset to enter a position and normal.");
            });

            ICOMMAND(giworldreset, "", (),
            {
                ++worldreceiver.revision;
                worldreadrequested = false;
            });
            ICOMMAND(giworldclear, "", (), clearworldreceiver());
            ICOMMAND(giworldreport, "", (),
            {
                describe();
                if(giworlddebug && worldreceiver.selected) worldreadrequested = true;
                else if(worldreceiver.selected) conoutf("Set giworlddebug to 1 through 5 to sample and read the HDR result.");
            });
        }
    }
}

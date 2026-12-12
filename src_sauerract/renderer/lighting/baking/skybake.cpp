#include "lightmapinternal.h"
#include "../lights.h"
#include "../gi/gi.h"
#include "../lighting.h"
#include "../probes/probes.h"
#include "../../raytracing/internal.h"
#include "../../renderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

extern string cfgname, sauerractcfgname;
extern bool writeLightTransfer(stream &file);

namespace renderer::lighting::baking
{
    VAR(skybakesamples, 1, 256, 16777216);
    VAR(skybakebatchsize, 1, 65536, 524288);
    VAR(skybakesamplesperpass, 1, 1, 16);
    VAR(skybakeadaptive, 0, 0, 1);
    VAR(skybakedebug, 0, 0, 8);

    VARP(gibakesamples, 1, 2048, 16777216);
    VARP(gibakebounces, 1, 4, 32);
    VARP(gibakebatchsize, 1, 65536, 524288);
    VARP(gibakesamplesperpass, 1, 1, 16);
    VARP(gibakerussianroulette, 0, 1, 1);
    VARP(gibakeenvironmentimportance, 0, 1, 1);
    VARP(gibakeemissiveimportance, 0, 1, 1);
    VARP(gibakeadaptive, 0, 0, 1);
    VARP(gibakeadaptiveminsamples, 1, 64, 16777216);
    FVARP(gibakeadaptiveabsolute, 0, 0.0001f, 16);
    FVARP(gibakeadaptivethreshold, 0, 0.02f, 1);
    VARP(gibakeadaptiveresample, 0, 16, 1024);
    VARP(gibakestats, 0, 0, 1);
    VAR(lightmapraydiagnostics, 0, 0, 1);
    VARP(skybakedenoise, 0, 1, 1);
    VARP(gibakedenoise, 0, 1, 1);
    VAR(lightmapbakeraw, 0, 0, 1);
    VAR(gibakedebug, 0, 0, 11);
    VARP(lightmapbakehud, 0, 1, 1);
    VARP(lightmapbakepreview, 0, 1, 1);
    VAR(gibakeondemand, 0, 0, 1);
    VAR(lightmapvisibilitydebug, 0, 0, 6);
    VAR(lightmapvisibilityatlas, 0, 0, 1);
    VAR(lightmapvisibilitysignal, 0, 1, 1);
    VAR(lightmapvisibilitystats, 0, 0, 1);
    VARF(lightmapvisibilitystride, 1, 1, 4, resetlightmapvisibility(false));
    VAR(gibakeondemandpaths, 1, 16384, 1048576);
    VAR(lightmapscheduleonly, 0, 0, 1);

    namespace
    {
        constexpr int tracewidth = 1024, traceheight = 512, groupsize = 64, completionwords = 6;
        constexpr int maxbatch = tracewidth*traceheight;
        // The work header starts with two DispatchIndirectCommand records and one DrawArraysIndirectCommand.
        // Visibility, eligibility and trace counters occupy the remaining words before the compact receiver pairs.
        constexpr uint workheader = 32, gathercommand = 3*sizeof(uint), drawcommand = 6*sizeof(uint);
        using Pixel = std::array<uint, 4>;
        struct Receiver
        {
            vec4 position, error, geometric, sampling;
            Pixel id;
        };
        struct Moments
        {
            vec4 mean, variance;
            Pixel work, paths, rayevents;
            vec4 raymetrics;
        };
        struct BatchTexel
        {
            Receiver receiver;
            Moments moments;
        };
        static_assert(sizeof(Receiver) == 80 && sizeof(Moments) == 96 && sizeof(BatchTexel) == 176 && sizeof(Pixel) == 16);

        struct Placement
        {
            std::vector<uint> charts, chartends, paddingends;
            GLuint pixels = 0, gpupadding = 0;
            size_t pixelcount = 0;
        };
        struct Page
        {
            GLuint history = 0, stats = 0, filtered = 0, sparsedirty = 0;
            uint dirtyfirst = ~0u, dirtyend = 0;
            bool published = false, sparsepending = false;
        };

        struct Export
        {
            std::unique_ptr<stream> file;
            string path, temporary, source, destination;
            GLuint buffer = 0;
            GLsync fence = nullptr;
            uint page = 0;
            bool retained = false, embedprobes = false;
            uint64_t key = 0, sourceversion = 0;
            PFNGLFENCESYNCPROC fencesync = nullptr;
            PFNGLCLIENTWAITSYNCPROC pollsync = nullptr;
            PFNGLDELETESYNCPROC deletesync = nullptr;

            void close(bool discard)
            {
                file.reset();
                if(fence) deletesync(fence);
                if(buffer) glDeleteBuffers_(1, &buffer);
                if(discard && *source) remove(source);
                fence = nullptr;
                buffer = 0;
                page = 0;
                retained = embedprobes = false;
                key = sourceversion = 0;
                *source = 0;
            }
        } output, pairedoutput;
        uint64_t persistedkey = 0, persistedsource = 0, failedsource = 0;
        constexpr uint sidecarversion = 2;
        constexpr uint probessidecarversion = 3;
        // New saves use the first path. Fall back to the original path without replacing its files.
        constexpr const char *pairedextensions[] = { "gilmap2", "gilmap" };
        string persistedpath = "";
        constexpr uint64_t hashseed = 14695981039346656037ull;
        constexpr uint64_t sidecarheadersize = 36, sidecarfootersize = 8;
        string savedmap = "";
        uint savedmapcrc = 0;

        uint64_t hashbytes(uint64_t hash, const void *bytes, size_t count)
        {
            const auto *data = static_cast<const uchar *>(bytes);
            for(size_t i = 0; i < count; ++i) hash = (hash ^ data[i])*1099511628211ull;
            return hash;
        }

        struct LightKey : stream
        {
            uint64_t key;
            explicit LightKey(uint64_t key) : key(key)
            {
            }
            void close() override {}
            bool end() override
            {
                return false;
            }
            size_t write(const void *bytes, size_t count) override
            {
                key = hashbytes(key, bytes, count);
                return count;
            }
        };

        uint64_t cachechartkey(const LightmapLayout &layout, uint64_t key)
        {
            const auto append = [&](const auto &values) { key = hashbytes(key, &values, sizeof(values)); };
            for(const auto &chart : layout.charts)
            {
                const uint range[] = { chart.page, chart.surface, chart.firsttriangle, chart.triangles };
                append(range);
                for(const LightmapRect &rect : { chart.tile, chart.samples, chart.atlas })
                {
                    const int rectangle[] = { rect.x, rect.y, rect.w, rect.h };
                    append(rectangle);
                }
            }
            for(const auto &triangle : layout.triangles)
            {
                const uint indices[] = { triangle.texture, triangle.layertexture, triangle.firstchart, triangle.charts };
                append(indices);
                for(uint index : triangle.index) append(triangle.array->vdata[index].pos);
            }
            return key;
        }

        uint64_t staticentitykey(uint64_t key)
        {
            const auto append = [&](const auto &values) { key = hashbytes(key, &values, sizeof(values)); };
            const auto &mapentities = entities::getents();
            for(int type : { ET_MAPMODEL, ET_LIGHT, ET_SPOTLIGHT }) loopv(mapentities)
            {
                const extentity &entity = *mapentities[i];
                if(entity.type != type) continue;
                append(entity.type);
                append(entity.o);
                const short attributes[] = { entity.attr1, entity.attr2, entity.attr3, entity.attr4, entity.attr5 };
                append(attributes);
            }
            LightKey lightkey(key);
            writeLightTransfer(lightkey);
            key = lightkey.key;
            return key;
        }

        uint64_t sceneinputskey()
        {
            uint64_t key = staticentitykey(hashseed);
            const auto &mapentities = entities::getents();
            loopv(mapentities) if(mapentities[i]->type == ET_MAPMODEL)
            {
                const char *name = mapmodelname(mapentities[i]->attr2);
                if(name) key = hashbytes(key, name, strlen(name) + 1);
            }
            for(const char *name : { "skybox", "lightingskyhdr" })
            {
                const ident *id = getident(name);
                if(id && id->type == ID_SVAR) key = hashbytes(key, *id->storage.s, strlen(*id->storage.s) + 1);
            }
            for(const char *name : { "sunlight", "moonlight", "skyboxcolour", "yawsky", "atmo", "atmosunlight",
                                     "lightingsky", "lightingsun", "lightingpoint", "lightingspot", "lightingarea" })
            {
                const int value = getvar(name);
                key = hashbytes(key, &value, sizeof(value));
            }
            for(const char *name : { "sunlightscale", "sunlightyaw", "sunlightpitch", "moonlightscale", "moonlightyaw", "moonlightpitch",
                                     "spinsky", "lightingskyintensity", "lightingskyconstant", "lightingskysolyaw", "lightingskysolpitch",
                                     "lightingskysolradius", "atmoplanetsize", "atmoheight", "atmobright", "atmosunlightscale", "atmohaze",
                                     "atmodensity", "atmoozone", "atmomultiscatter", "atmomieanisotropy", "atmoalpha",
                                     "lightingpointemissionradius", "lightingspotemissionradius" })
            {
                const float value = getfvar(name);
                key = hashbytes(key, &value, sizeof(value));
            }
            return key;
        }

        uint64_t cachelayoutkey(const LightmapLayout &layout)
        {
            uint64_t key = hashseed;
            const auto append = [&](const auto &values) { key = hashbytes(key, &values, sizeof(values)); };
            const uint sizes[] = { uint(layout.size), uint(layout.padding), uint(layout.pages.size()),
                                   uint(layout.charts.size()), uint(layout.triangles.size()) };
            append(sizes);
            append(layout.density);
            const float lighting[] = { getfvar("lightingskyintensity"), pbrroughnessscale, pbrspecularscale,
                                       getfvar("lightingpointemissionradius"), getfvar("lightingspotemissionradius") };
            append(lighting);
            const int sources[] = { getvar("lightingsky"), lightingpoint, lightingspot, lightingarea, getvar("lightingsun") };
            append(sources);
            key = staticentitykey(key);
            key = cachechartkey(layout, key);
            for(const char *name : { "sauerract/config/default_map_settings.cfg", static_cast<const char *>(cfgname),
                                     static_cast<const char *>(sauerractcfgname) })
            {
                std::unique_ptr<stream> file(openfile(name, "rb"));
                const uchar present = file != nullptr;
                append(present);
                if(!file) continue;
                uchar bytes[4096];
                while(const size_t count = file->read(bytes, sizeof(bytes))) key = hashbytes(key, bytes, count);
            }
            return key;
        }

        enum Run { IDLE, RUNNING, PAUSED, CANCELLED, COMPLETE };

        struct VisibleWork
        {
            enum Stage { EMPTY, SELECTING, READY, FINISHING };
            struct PageCursor { uint visits = 0, fair = 0; };
            Stage stage = EMPTY;
            GLuint gpu = 0, buckets = 0, readback = 0;
            GLsync fence = nullptr;
            uint page = 0, reportpage = 0, cursor = 0, capacity = 0, count = 0, samples = 1;
            uint batchlimit = 0;
            std::vector<PageCursor> iterations;
            std::vector<uint> items;
            std::array<uint, workheader> stats = {};
            uint64_t accepted = 0, paths = 0, closest = 0, any = 0, completed = 0, attempts = 0;
            int started = 0;

            void release();
            bool allocate(uint limit);
            bool copy(bool completion);
            bool poll();
        };
        struct Bake
        {
            const BakeSignal signal;
            Run bakestate = IDLE;
            BakeEnvironment previous = {};
            bool haveenvironment = false, restored = false, dirty = false, previousdirty = false, sealed = false;
            const char *waiting = "";
            uint currentpage = 0, firsttexel = 0, submittedpages = 0, sweep = 0;
            uint64_t confirmedsamples = 0;
            size_t sweeptexels = 0;
            uint confirmedpending = ~0u, confirmedexhausted = 0;
            int sweepsamples = 0, target = 0, adaptive = -1, stallSweeps = 0;
            int minSamples = 0, resample = 0;
            float absolute = 0, relative = 0;
            bool probe = false, retry = false, publicationfailed = false, swept = false;
            bool sparse = false;
            GLuint pending = 0, readback = 0;
            int lastpublish = 0;
            int lastfilter = 0;
            float skyintensity = -1, previousskyintensity = -1;
            uint64_t publication = 0;
            int filteriterations = 0;
            GLuint filterchanges = 0;
            bool filterpending = false, filterfailed = false;
            std::vector<uchar> filterdirty;
            GLsync fence = nullptr;
            double seconds = 0;
            Uint64 lastsubmit = 0;
            std::vector<Page> pages;
            std::vector<std::array<GLuint, 2>> previousdisplay;
            VisibleWork visible;

            bool indirect() const
            {
                return signal == INDIRECT_BAKE;
            }

            const char *name() const
            {
                return indirect() ? "GI bake" : "Sky bake";
            }

            int sampletarget() const
            {
                return indirect() ? gibakesamples : skybakesamples;
            }

            bool adapt() const
            {
                return indirect() ? gibakeadaptive : skybakeadaptive;
            }

            bool wantsondemand() const
            {
                return !restored && !dirty && previousdisplay.empty() && bakestate != COMPLETE && bakestate != PAUSED;
            }

            int denoiseiterations() const
            {
                if(!(indirect() ? gibakedenoise : skybakedenoise)) return 0;
                return clamp(getvar(indirect() ? "gispatialiterations" : "skylightingspatialiterations"), 1, 6);
            }

            profiling::Pass pass(profiling::Pass skyPass) const
            {
                return indirect() ? profiling::Pass(profiling::GIBAKE_RECEIVERS + (skyPass - profiling::SKYBAKE_RECEIVERS)) : skyPass;
            }

            void endpoll();
            bool hasdisplay() const
            {
                return !previousdisplay.empty() || (lastpublish && !publicationfailed);
            }

            bool publicationready() const;
            void releasepreviousdisplay();
            void resetpages(bool keepdisplay = false, bool capture = true);
            GLuint displaytexture(uint page, bool raw) const;
            void stop(Run state);
            void start();
            bool environment(const BakeEnvironment &key, bool automatic = false);
            void wait(const char *reason);
            void status() const;
            void hudstatus(string &line, size_t valid) const;
            void batch(Shader &trace);
            bool selectvisible(int paths);
            void sparsebatch(Shader &trace);
            void pollvisible();
            void publishvisible();
            void publish(bool preview);
            void denoise();
            void updateatlas();
        };
        Bake sky = { SKY_BAKE }, gi = { INDIRECT_BAKE };
        uint64_t publicationrevision = 0, compatibleprobes = 0, previousdisplayprobes = 0, retainedsource = 0;
        int lastpreviewupdate = 0;
        enum class FullBake { Idle, Sky, Lightmaps, Probes, Saving };
        FullBake fullstage = FullBake::Idle;
        const char *fullstatus = nullptr;
        uint64_t fullconfig = 0, fulllayoutrevision = 0;
        uint64_t fullmaterialsignature = 0;
        uint fullgeometry = 0, fullskyrevision = 0, fullatmosphererevision = 0;
        bool fullsceneready = false;
        int fullsize = 0, fullpadding = 0;
        float fulldensity = 0, fullrotation = 0;
        uint fullmapcrc = 0;

        void startfullbake();
        void cancelfullbake(const char *reason, bool failed = false);
        void advancefullbake();

        Bake &bake(BakeSignal signal)
        {
            return signal == INDIRECT_BAKE ? gi : sky;
        }

        bool written, failedprogram, failedsparseprogram, failedsave;
        enum UpdateStage { GATHER, MERGE, PUBLISH, SPARSE_GATHER, SPARSE_MERGE, SPARSE_PUBLISH, UPDATE_STAGES };
        GLuint batchbuffer, updateprograms[UPDATE_STAGES], tracefbo, dummy;
        uint programtickets[UPDATE_STAGES], scratchcount;
        std::vector<Placement> placements;
        std::vector<BatchTexel> receivers;
        struct VisiblePage
        {
            GLuint buffer = 0;
            uint frame = 0;
            size_t bytes = 0;
            bool failed = false;
        };
        std::vector<VisiblePage> visiblepages;
        uint visibilityframe;
        int visibilityphase;
        GLuint visibilityreset, visibilityschedule;
        uint visibilityresetticket, visibilityscheduleticket;
        bool visibilityresetfailed, visibilityschedulefailed;
        GLuint filterprogram, filterguides, filterscratch[2];
        uint filterticket;
        bool filtershaderfailed;
        PFNGLFENCESYNCPROC fencesync;
        PFNGLCLIENTWAITSYNCPROC pollsync;
        PFNGLDELETESYNCPROC deletesync;

        struct BufferBinding
        {
            GLuint index;
            GLint name;
            GLint64 offset, size;

            explicit BufferBinding(GLuint index) : index(index)
            {
                glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, index, &name);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, index, &offset);
                glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, index, &size);
            }

            ~BufferBinding()
            {
                if(name && size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, index, name, GLintptr(offset), GLsizeiptr(size));
                else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, index, name);
            }
        };

        struct BatchBindings
        {
            GLint generic, program, active, texture, framebuffer, viewport[4], images[2][6];
            static constexpr GLenum imageparams[] = { GL_IMAGE_BINDING_NAME, GL_IMAGE_BINDING_LEVEL, GL_IMAGE_BINDING_LAYERED,
                                                      GL_IMAGE_BINDING_LAYER, GL_IMAGE_BINDING_ACCESS, GL_IMAGE_BINDING_FORMAT };

            BatchBindings()
            {
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                glGetIntegerv(GL_CURRENT_PROGRAM, &program);
                glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
                glActiveTexture_(GL_TEXTURE0);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
                glGetIntegerv(GL_VIEWPORT, viewport);
                loopi(2) loopj(6) glGetIntegeri_v_(imageparams[j], i, &images[i][j]);
            }

            ~BatchBindings()
            {
                loopi(2)
                {
                    const GLint *image = images[i];
                    if(image[0]) glBindImageTexture_(i, image[0], image[1], image[2], image[3], image[4], image[5]);
                    else glBindImageTexture_(i, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_R8);
                }
                glUseProgram_(program);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, framebuffer);
                glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
                glBindTexture(GL_TEXTURE_2D, texture);
                glActiveTexture_(active);
            }
        };

        bool upload(GLuint &buffer, size_t bytes, const void *data, GLenum usage)
        {
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;) if(glerr) glerror(__FILE__, __LINE__, error);
            if(!buffer) glGenBuffers_(1, &buffer);
            if(!buffer) return false;
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffer);
            glBufferData_(GL_SHADER_STORAGE_BUFFER, bytes, data, usage);
            if(glGetError() == GL_NO_ERROR) return true;
            glDeleteBuffers_(1, &buffer);
            buffer = 0;
            return false;
        }

        bool visibilityprogram(GLuint &program, uint &ticket, bool &failed, const char *name, const char *alias, const char *file)
        {
            if(failed) return false;
            if(program) return true;
            if(!ticket)
            {
                const int flags = identflags;
                identflags &= ~IDF_PERSIST;
                const bool loaded = execfile(file);
                identflags = flags;
                std::unique_ptr<char[]> source(loaded ? executestr(alias) : nullptr);
                if(!source || !source[0])
                {
                    failed = true;
                    return false;
                }
                const char *sources[] = { "#version 430\n", source.get() };
                ticket = queuecomputeprogram(name, sources, 2);
            }
            if(!pollcomputeprogram(ticket, program)) return false;
            failed = !program;
            return !failed;
        }

        void prepareplacements(const LightmapLayout &layout);

        bool preparevisiblepage(VisiblePage &page, uint index)
        {
            if(page.buffer) return true;
            const LightmapLayout &layout = lightmaplayout();
            const size_t valid = layout.pages[index].valid, area = size_t(layout.size)*layout.size;
            if(page.failed) return false;
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            const size_t words = 4 + area + 2*valid;
            if(words*sizeof(uint) > size_t(limit))
            {
                page.failed = true;
                conoutf(CON_WARN, "Lightmap visibility page %u exceeds the GPU's storage block size.", index);
                return false;
            }
            prepareplacements(layout);
            std::vector<uint> data(words, 0);
            uint base = 0;
            std::vector<int> dilation;
            for(uint id : placements[index].charts)
            {
                const LightmapChart &chart = layout.charts[id];
                lightmapdilation(layout, chart, dilation);
                for(uint i = 0; i < dilation.size(); ++i)
                    if(dilation[i] >= 0)
                        data[4 + size_t(chart.atlas.y + i/chart.atlas.w)*layout.size + chart.atlas.x + i%chart.atlas.w] =
                            base + uint(dilation[i]) + 1;
                base += uint(chart.texels);
            }
            GLint previous;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            const bool ready = upload(page.buffer, data.size()*sizeof(uint), data.data(), GL_DYNAMIC_COPY);
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, previous);
            page.failed = !ready;
            if(ready) page.bytes = data.size()*sizeof(uint);
            else conoutf(CON_WARN, "Could not allocate visibility for lightmap page %u.", index);
            return ready;
        }

        bool preparesync()
        {
            if(!fencesync)
            {
                fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
                pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
                deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            }
            return fencesync && pollsync && deletesync && glMapBufferRange_ && glUnmapBuffer_ && glCopyBufferSubData_;
        }

        void VisibleWork::release()
        {
            if(fence) deletesync(fence);
            const GLuint buffers[] = { gpu, buckets, readback };
            if(gpu || buckets || readback) glDeleteBuffers_(3, buffers);
            *this = VisibleWork();
        }

        bool VisibleWork::allocate(uint limit)
        {
            if(limit <= capacity) return true;
            const size_t bytes = (workheader + 2*size_t(limit))*sizeof(uint);
            capacity = 0;
            if(!upload(gpu, bytes, nullptr, GL_DYNAMIC_COPY) ||
               !upload(buckets, 8*size_t(limit)*sizeof(uint), nullptr, GL_DYNAMIC_COPY) ||
               !upload(readback, bytes, nullptr, GL_STREAM_READ)) return false;
            capacity = limit;
            return true;
        }

        bool VisibleWork::copy(bool completion)
        {
            GLint source, destination;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &source);
            glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &destination);
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            glBindBuffer_(GL_COPY_READ_BUFFER, gpu);
            glBindBuffer_(GL_COPY_WRITE_BUFFER, readback);
            {
                profiling::Scope timer(profiling::LIGHTMAP_VISIBLE_STAGING);
                glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0,
                                     (workheader + (completion ? 0 : 2*batchlimit))*sizeof(uint));
            }
            glBindBuffer_(GL_COPY_WRITE_BUFFER, destination);
            glBindBuffer_(GL_COPY_READ_BUFFER, source);
            fence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            stage = fence ? (completion ? FINISHING : SELECTING) : EMPTY;
            return fence != nullptr;
        }

        bool VisibleWork::poll()
        {
            if(!fence) return false;
            const GLenum state = pollsync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
            if(state == GL_TIMEOUT_EXPIRED) return false;
            const Stage previous = stage;
            deletesync(fence);
            fence = nullptr;
            stage = EMPTY;
            if(state == GL_WAIT_FAILED) return false;

            GLint old;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &old);
            glBindBuffer_(GL_COPY_READ_BUFFER, readback);
            const size_t words = workheader + (previous == SELECTING ? 2*batchlimit : 0);
            const uint *data = static_cast<const uint *>(glMapBufferRange_(GL_COPY_READ_BUFFER, 0, words*sizeof(uint), GL_MAP_READ_BIT));
            bool read = false;
            if(data)
            {
                std::copy(data, data + workheader, stats.begin());
                reportpage = page;
                count = stats[19];
                if(previous == SELECTING && count && count <= batchlimit)
                {
                    items.assign(data + workheader, data + workheader + 2*count);
                    stage = READY;
                }
                read = glUnmapBuffer_(GL_COPY_READ_BUFFER) != GL_FALSE;
            }
            glBindBuffer_(GL_COPY_READ_BUFFER, old);
            if(!read) stage = EMPTY;
            return read;
        }

        void Bake::endpoll()
        {
            if(fence) deletesync(fence);
            if(pending) glDeleteBuffers_(1, &pending);
            fence = nullptr;
            pending = 0;
            if(readback) glDeleteBuffers_(1, &readback);
            readback = 0;
        }

        void Bake::releasepreviousdisplay()
        {
            if(previousdisplay.empty()) return;
            previousdisplayprobes = 0;
            previousdirty = false;
            previousskyintensity = -1;
            for(const auto &textures : previousdisplay) glDeleteTextures(GLsizei(textures.size()), textures.data());
            previousdisplay.clear();
        }

        void Bake::resetpages(bool keepdisplay, bool capture)
        {
            if(!keepdisplay) releasepreviousdisplay();
            else if(capture && previousdisplay.empty() && lastpublish && !publicationfailed)
            {
                if(!previousdisplayprobes) previousdisplayprobes = lightmapprobesource();
                previousdirty = dirty;
                previousskyintensity = skyintensity;
                previousdisplay.resize(pages.size());
                for(uint i = 0; i < pages.size(); ++i)
                {
                    Page &page = pages[i];
                    if(!page.published) continue;
                    GLuint &raw = lightmapbaketexture(signal, i);
                    const GLuint filtered = probebakedtexture(signal, i) != raw ? page.filtered : 0;
                    previousdisplay[i] = { raw, filtered };
                    raw = 0;
                    if(filtered) page.filtered = 0;
                }
            }
            endpoll();
            visible.release();
            compatibleprobes = 0;
            invalidatelightmapraydebug();
            if(!indirect())
            {
                output.close(true);
                written = failedsave = false;
            }
            for(uint i = 0; i < pages.size(); ++i)
            {
                const Page &page = pages[i];
                if(page.stats || (restored && page.published))
                {
                    if(page.stats) glDeleteTextures(1, &page.stats);
                    GLuint &texture = lightmapbaketexture(signal, i);
                    glDeleteTextures(1, &texture);
                    texture = 0;
                }
                if(page.history) glDeleteBuffers_(1, &page.history);
                if(page.sparsedirty) glDeleteBuffers_(1, &page.sparsedirty);
                if(page.filtered) glDeleteTextures(1, &page.filtered);
            }
            pages.clear();
            restored = sealed = false;
            if(pairedoutput.file) pairedoutput.close(true);
            if(!keepdisplay) persistedkey = persistedsource = failedsource = 0;
            currentpage = firsttexel = submittedpages = sweep = 0;
            confirmedsamples = 0;
            sweeptexels = 0;
            confirmedpending = ~0u;
            confirmedexhausted = 0;
            sweepsamples = target = 0;
            adaptive = -1;
            stallSweeps = 0;
            probe = retry = false;
            publicationfailed = false;
            swept = sparse = false;
            seconds = 0;
            lastsubmit = 0;
            lastpublish = lastfilter = 0;
            skyintensity = -1;
            publication = 0;
            filteriterations = 0;
            if(filterchanges) glDeleteBuffers_(1, &filterchanges);
            filterchanges = 0;
            filterpending = filterfailed = false;
            filterdirty.clear();
        }

        void Bake::stop(Run state)
        {
            bakestate = state;
            lastsubmit = 0;
            raytracing::require(raytracing::SKY_BAKE, fullbakeactive() || sky.bakestate == RUNNING || gi.bakestate == RUNNING);
        }

        bool preparestart(bool resume = false)
        {
            if(mainmenu || !worldroot || !*game::getclientmap())
            {
                conoutf("Load or save a named map before baking.");
                return false;
            }
            if(!getvar("lightmaps")) setvar("lightmaps", 1);
            if(!resume) applylightmapbakeconfiguration();
            return true;
        }

        void Bake::start()
        {
            if(visible.stage != VisibleWork::FINISHING) visible.release();
            if(restored || dirty) resetpages(true);
            else compatibleprobes = 0;
            dirty = false;
            sealed = false;
            if(indirect() && bakestate == COMPLETE && adapt()) probe = true;
            if(confirmedexhausted)
            {
                endpoll();
                currentpage = firsttexel = 0;
                sweeptexels = 0;
                swept = false;
                retry = true;
            }
            stallSweeps = 0;
            publicationfailed = false;
            waiting = "";
            stop(RUNNING);
        }

        void startbake(Bake &job, bool resume = false)
        {
            if(fullbakeactive())
            {
                if(resume && job.bakestate == PAUSED) job.start();
                else conoutf("A lighting bake is already in progress.");
                return;
            }
            if(preparestart(resume)) job.start();
        }

        bool prepareupdates(bool sparse = false)
        {
            bool &failed = sparse ? failedsparseprogram : failedprogram;
            if(failed) return false;
            for(int stage = sparse ? SPARSE_GATHER : GATHER; stage <= (sparse ? SPARSE_PUBLISH : PUBLISH); ++stage)
            {
                GLuint &program = updateprograms[stage];
                uint &ticket = programtickets[stage];
                if(program) continue;
                if(!ticket)
                {
                    std::unique_ptr<char[]> source(executestr("skybakeupdatessource"));
                    if(!source || !source[0]) return false;
                    defformatstring(header, "#version 430\n#define BAKE_UPDATE_STAGE %d\n", stage);
                    const char *sources[] = { header, source.get() };
                    const char *names[] = { "Lightmap bake history gather", "Lightmap bake accumulation", "Lightmap bake atlas update",
                                            "Visible bake history gather", "Visible bake accumulation", "Visible bake atlas update" };
                    ticket = queuecomputeprogram(names[stage], sources, 2);
                }
                if(!pollcomputeprogram(ticket, program)) return false;
                const char *required = stage == PUBLISH || stage == SPARSE_PUBLISH ? "skyBakePixelCount" : "skyBakeBatch";
                failed = !program || glGetUniformLocation_(program, required) < 0;
                if(failed)
                {
                    conoutf(CON_ERROR, "Lightmap update stage %d could not bind uniform %s.", stage, required);
                    return false;
                }
            }
            return true;
        }

        void releasefiltergeometry()
        {
            if(filterguides) glDeleteBuffers_(1, &filterguides);
            glDeleteBuffers_(2, filterscratch);
            filterguides = filterscratch[0] = filterscratch[1] = 0;
        }

        bool preparefilterprogram()
        {
            if(filtershaderfailed) return false;
            if(filterprogram) return true;
            if(!filterticket)
            {
                const int flags = identflags;
                identflags &= ~IDF_PERSIST;
                const bool loaded = execfile("sauerract/config/glsl/lighting/spatial.cfg") &&
                                    execfile("sauerract/config/glsl/raytracing/baking/lightmapdenoise.cfg");
                identflags = flags;
                std::unique_ptr<char[]> source(loaded ? executestr("lightmapdenoisesource") : nullptr);
                if(!source || !source[0])
                {
                    filtershaderfailed = true;
                    return false;
                }
                const char *sources[] = { "#version 430\n", source.get() };
                filterticket = queuecomputeprogram("Geometry-guided lightmap spatial filter", sources, 2);
            }
            if(!pollcomputeprogram(filterticket, filterprogram)) return false;
            filtershaderfailed = !filterprogram || glGetUniformLocation_(filterprogram, "lightmapFilterRange") < 0;
            if(filtershaderfailed) conoutf(CON_WARN, "Lightmap denoising could not load its compute shader.");
            return !filtershaderfailed;
        }

        bool preparefiltergeometry(const LightmapLayout &layout)
        {
            if(filterguides) return true;
            static_assert(sizeof(LightmapFilterGuide) == 80);
            GLint64 maxblock = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &maxblock);
            const size_t count = layout.texels.size();
            if(count*sizeof(LightmapFilterGuide) > size_t(maxblock)) return false;
            std::vector<LightmapFilterGuide> guides;
            buildlightmapfilterguides(layout, guides);
            if(upload(filterguides, count*sizeof(LightmapFilterGuide), guides.data(), GL_STATIC_DRAW) &&
               upload(filterscratch[0], count*2*sizeof(vec4), nullptr, GL_DYNAMIC_COPY) &&
               upload(filterscratch[1], count*2*sizeof(vec4), nullptr, GL_DYNAMIC_COPY)) return true;
            releasefiltergeometry();
            return false;
        }

        bool prepareplacement(const LightmapPage &atlas, const LightmapLayout &layout, Placement &page)
        {
            if(page.pixels) return true;
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if((atlas.valid + atlas.padding)*sizeof(Pixel) > size_t(limit)) return false;
            std::vector<Pixel> pixels(atlas.valid + atlas.padding);
            std::vector<int> dilation;
            page.paddingends.assign(atlas.valid + 1, 0);
            uint base = 0;
            page.chartends.clear();
            for(uint id : page.charts)
            {
                const LightmapChart &chart = layout.charts[id];
                for(uint i = 0; i < chart.texels; ++i)
                {
                    const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                    pixels[base + i] = { uint(chart.atlas.x + texel.x), uint(chart.atlas.y + texel.y), base + i,
                                         uint(chart.firsttexel + i) << 1 };
                }
                if(layout.padding)
                {
                    lightmapdilation(layout, chart, dilation);
                    for(uint i = 0; i < dilation.size(); ++i)
                    {
                        if(dilation[i] < 0) continue;
                        const uint source = base + uint(dilation[i]), x = chart.atlas.x + i%chart.atlas.w, y = chart.atlas.y + i/chart.atlas.w;
                        if(pixels[source][0] != x || pixels[source][1] != y) ++page.paddingends[source + 1];
                    }
                }
                base += uint(chart.texels);
                page.chartends.push_back(base);
            }
            for(size_t i = 1; i < page.paddingends.size(); ++i) page.paddingends[i] += page.paddingends[i - 1];
            if(atlas.padding)
            {
                std::vector<uint> next = page.paddingends;
                base = 0;
                for(uint id : page.charts)
                {
                    const LightmapChart &chart = layout.charts[id];
                    lightmapdilation(layout, chart, dilation);
                    for(uint i = 0; i < dilation.size(); ++i)
                    {
                        if(dilation[i] < 0) continue;
                        const uint source = base + uint(dilation[i]), x = chart.atlas.x + i%chart.atlas.w, y = chart.atlas.y + i/chart.atlas.w;
                        if(pixels[source][0] != x || pixels[source][1] != y)
                            pixels[atlas.valid + next[source]++] = { x, y, source, pixels[source][3] | 1u };
                    }
                    base += uint(chart.texels);
                }
            }

            if(!upload(page.pixels, pixels.size()*sizeof(Pixel), pixels.data(), GL_STATIC_DRAW)) return false;
            page.pixelcount = pixels.size();
            return true;
        }

        bool preparepage(BakeSignal signal, uint index, const LightmapLayout &layout, Page &page)
        {
            if(page.history) return true;
            const LightmapPage &atlas = layout.pages[index];
            GLint64 limit = 0;
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
            if(atlas.valid*sizeof(Moments) > size_t(limit)) return false;
            const std::vector<uint> zero(max(atlas.valid*sizeof(Moments)/4, size_t(layout.size)*layout.size*4), 0);
            if(!upload(page.history, atlas.valid*sizeof(Moments), zero.data(), GL_DYNAMIC_COPY)) return false;
            GLuint &texture = lightmapbaketexture(signal, index);
            const GLuint baked = createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, zero.data(), true);
            page.stats = createlightmaptexture(layout.size, GL_RGBA32F, GL_FLOAT, zero.data(), false);
            if(!baked || !page.stats)
            {
                if(baked) glDeleteTextures(1, &baked);
                if(page.stats) glDeleteTextures(1, &page.stats);
                glDeleteBuffers_(1, &page.history);
                page.history = page.stats = 0;
                return false;
            }
            if(texture) glDeleteTextures(1, &texture);
            texture = baked;
            return true;
        }

        uint bakehash(uint value)
        {
            value = (value ^ (value >> 16))*0x7feb352du;
            value = (value ^ (value >> 15))*0x846ca68bu;
            return value ^ (value >> 16);
        }

        uint bakevertexhash(const vec &position)
        {
            return bakehash(uint(int(position.x*8))) ^ bakehash(uint(int(position.y*8)) + 0x9e3779b9u) ^
                   bakehash(uint(int(position.z*8)) + 0x85ebca77u);
        }

        void reconstructreceiver(const LightmapLayout &layout, const LightmapChart &chart, uint index, uint sweep)
        {
            const LightmapTexel &texel = layout.texels[chart.firsttexel + index];
            // Sample overlapping tiles in the same order and spread sweeps across the covered strata.
            const uint phase = bakehash(texel.seed) + sweep*0x9e3779b9u;
            const LightmapStratum stratum = lightmapstratum(layout, chart, texel, double(phase)/4294967296.0);
            const LightmapTriangle &triangle = layout.triangles[stratum.triangle];
            const LightmapReceiver receiver = lightmapreceiver(triangle, stratum.triangle, stratum.weights);
            uint signature = 0;
            bool suspect = false;
            if(lightmapraydiagnostics)
            {
                for(uint vertex : triangle.index) signature += bakevertexhash(triangle.array->vdata[vertex].pos);
                suspect = lightmapinvalidorigin(triangle, receiver);
            }
            receivers.push_back({ { vec4(receiver.position, 0), vec4(receiver.positionerror, float(suspect)), vec4(receiver.geometric, 0),
                                  vec4(receiver.sampling, 0), { texel.seed, chart.surface, signature, 0 } }, {} });
        }

        void reconstruct(const LightmapLayout &layout, const Placement &page, uint first, uint count, uint sweep)
        {
            receivers.clear();
            receivers.reserve(count);
            uint base = 0;
            for(uint id : page.charts)
            {
                const LightmapChart &chart = layout.charts[id];
                const uint end = base + uint(chart.texels);
                for(uint index = max(base, first); index < min(end, first + count); ++index)
                    reconstructreceiver(layout, chart, index - base, sweep);
                if(end >= first + count) break;
                base = end;
            }
        }

        void prepareplacements(const LightmapLayout &layout)
        {
            if(!placements.empty()) return;
            placements.resize(layout.pages.size());
            for(uint i = 0; i < layout.charts.size(); ++i)
                if(layout.charts[i].texels) placements[layout.charts[i].page].charts.push_back(i);
        }

        bool preparetracefbo()
        {
            if(tracefbo) return true;
            glGenRenderbuffers_(1, &dummy);
            if(!dummy) return false;
            GLint previous;
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &previous);
            glBindRenderbuffer_(GL_RENDERBUFFER, dummy);
            glRenderbufferStorage_(GL_RENDERBUFFER, GL_RGBA8, tracewidth, traceheight);
            glBindRenderbuffer_(GL_RENDERBUFFER, previous);
            glGenFramebuffers_(1, &tracefbo);
            if(tracefbo)
            {
                glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
                glFramebufferRenderbuffer_(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, dummy);
                if(glCheckFramebufferStatus_(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) return true;
                glDeleteFramebuffers_(1, &tracefbo);
            }
            glDeleteRenderbuffers_(1, &dummy);
            tracefbo = dummy = 0;
            return false;
        }

        void dispatch(GLuint program, uint first, uint count, profiling::Pass pass)
        {
            if(!count) return;
            profiling::Scope timer(pass);
            constexpr uint maxrecords = 65535*groupsize;
            while(count)
            {
                const uint batch = min(count, maxrecords);
                glUniform1i_(glGetUniformLocation_(program, "skyBakePixelBase"), first);
                glUniform1i_(glGetUniformLocation_(program, "skyBakePixelCount"), batch);
                glDispatchCompute_((batch + groupsize - 1)/groupsize, 1, 1);
                first += batch;
                count -= batch;
            }
        }

        bool writeheader(stream &file, const LightmapLayout &layout)
        {
            if(!file.putstring("SLMP") || !file.putlil<uint>(2) || !file.putlil<uint>(layout.size) || !file.putlil<uint>(layout.pages.size()) ||
               !file.putlil(layout.density) || !file.putlil<uint>(layout.padding) || !file.putlil<uint>(layout.charts.size())) return false;
            for(const LightmapChart &chart : layout.charts)
            {
                if(!file.putlil(chart.page) || !file.putlil(chart.surface)) return false;
                for(const LightmapRect &rect : { chart.tile, chart.samples, chart.atlas })
                    if(!file.putlil(rect.x) || !file.putlil(rect.y) || !file.putlil(rect.w) || !file.putlil(rect.h)) return false;
            }
            if(!file.putlil<uint>(layout.triangles.size())) return false;
            for(uint id = 0; id < layout.triangles.size(); ++id)
            {
                const LightmapTriangle &triangle = layout.triangles[id];
                const LightmapPolygon projection = layout.projections[id];
                loopi(3)
                {
                    const vec &pos = triangle.array->vdata[triangle.index[i]].pos;
                    if(!file.putlil(pos.x) || !file.putlil(pos.y) || !file.putlil(pos.z) ||
                       !file.putlil(projection.count ? float(projection.points[i].x) : 0.0f) ||
                       !file.putlil(projection.count ? float(projection.points[i].y) : 0.0f)) return false;
                }
                if(!file.putlil(triangle.charts)) return false;
                for(uint ref = triangle.firstchart; ref < triangle.firstchart + triangle.charts; ++ref)
                    if(!file.putlil(layout.trianglecharts[ref])) return false;
            }
            return true;
        }

        bool writemapping(stream &file, const LightmapMapping &mapping, uint dirty, float intensity)
        {
            std::vector<uint> words;
            words.push_back(dirty);
            words.push_back(uint(mapping.atlas.charts.size()));
            words.push_back(uint(mapping.triangles.size()));
            words.push_back(uint(mapping.atlas.trianglecharts.size()));
            const uint64_t scene = sceneinputskey();
            words.push_back(uint(scene));
            words.push_back(uint(scene >> 32));
            uint intensitybits;
            memcpy(&intensitybits, &intensity, sizeof(intensitybits));
            words.push_back(intensitybits);
            for(const LightmapChart &chart : mapping.atlas.charts)
            {
                words.push_back(chart.page);
                for(const LightmapRect &rect : { chart.tile, chart.samples, chart.atlas })
                    for(int value : { rect.x, rect.y, rect.w, rect.h }) words.push_back(uint(value));
            }
            for(const LightmapMappedTriangle &triangle : mapping.triangles)
            {
                for(float value : triangle.positions)
                {
                    uint bits;
                    memcpy(&bits, &value, sizeof(bits));
                    words.push_back(bits);
                }
                for(const LightmapPoint &point : triangle.projection) for(double value : { point.x, point.y })
                {
                    uint64_t bits;
                    memcpy(&bits, &value, sizeof(bits));
                    words.push_back(uint(bits));
                    words.push_back(uint(bits >> 32));
                }
                words.push_back(triangle.firstchart);
                words.push_back(triangle.charts);
            }
            words.insert(words.end(), mapping.atlas.trianglecharts.begin(), mapping.atlas.trianglecharts.end());
            if(words.size()*sizeof(uint) + 8 > 128*1024*1024) return false;
            lilswap(words.data(), words.size());
            const uint64_t checksum = hashbytes(hashseed, words.data(), words.size()*sizeof(uint));
            return file.put(words.data(), words.size()) == words.size() &&
                   file.putlil(uint(checksum)) && file.putlil(uint(checksum >> 32));
        }

        bool readmapping(stream &file, stream::offset bytes, LightmapMapping &mapping, uint version, uint &dirty, float &intensity)
        {
            if(bytes < 36 || bytes > 128*1024*1024 || bytes%sizeof(uint)) return false;
            std::vector<uint> words(size_t(bytes)/sizeof(uint) - 2);
            if(file.get(words.data(), words.size()) != words.size()) return false;
            const uint64_t low = file.getlil<uint>(), high = file.getlil<uint>();
            if((low | (high << 32)) != hashbytes(hashseed, words.data(), words.size()*sizeof(uint))) return false;
            lilswap(words.data(), words.size());
            const uint charts = words[1], triangles = words[2], refs = words[3];
            const bool separate = version == probessidecarversion;
            if(words[0] > (separate ? 3u : 1u) || !charts || !triangles || 7 + 13ull*charts + 23ull*triangles + refs != words.size())
                return false;
            const uint64_t scene = uint64_t(words[4]) | (uint64_t(words[5]) << 32);
            dirty = scene != sceneinputskey() ? 3u : separate ? words[0] : words[0] ? 3u : 0u;
            memcpy(&intensity, &words[6], sizeof(intensity));
            if(!std::isfinite(intensity) || intensity < 0 || intensity > 1024) return false;
            size_t cursor = 7;
            LightmapLayout &atlas = mapping.atlas;
            atlas.charts.resize(charts);
            for(LightmapChart &chart : atlas.charts)
            {
                chart.page = words[cursor++];
                if(chart.page >= atlas.pages.size()) return false;
                for(LightmapRect *rect : { &chart.tile, &chart.samples, &chart.atlas })
                {
                    rect->x = int(words[cursor++]);
                    rect->y = int(words[cursor++]);
                    rect->w = int(words[cursor++]);
                    rect->h = int(words[cursor++]);
                    constexpr int gridlimit = 1 << 26;
                    if(rect->x < -gridlimit || rect->x > gridlimit || rect->y < -gridlimit || rect->y > gridlimit ||
                       rect->w <= 0 || rect->w > gridlimit || rect->h <= 0 || rect->h > gridlimit) return false;
                }
                const LightmapRect &rect = chart.atlas;
                if(rect.x < 0 || rect.y < 0 || rect.x + rect.w > atlas.size || rect.y + rect.h > atlas.size) return false;
                atlas.pages[chart.page].valid = 1;
            }
            mapping.triangles.resize(triangles);
            for(LightmapMappedTriangle &triangle : mapping.triangles)
            {
                for(float &value : triangle.positions)
                {
                    const uint bits = words[cursor++];
                    memcpy(&value, &bits, sizeof(value));
                    if(!std::isfinite(value)) return false;
                }
                for(LightmapPoint &point : triangle.projection) for(double *value : { &point.x, &point.y })
                {
                    const uint64_t lo = words[cursor++], hi = words[cursor++];
                    const uint64_t bits = lo | (hi << 32);
                    memcpy(value, &bits, sizeof(bits));
                    if(!std::isfinite(*value)) return false;
                }
                triangle.firstchart = words[cursor++];
                triangle.charts = words[cursor++];
                if(!triangle.charts || uint64_t(triangle.firstchart) + triangle.charts > refs) return false;
            }
            atlas.trianglecharts.assign(words.begin() + cursor, words.end());
            for(uint chart : atlas.trianglecharts) if(chart >= charts) return false;
            return true;
        }

        bool beginsave(Export &output, const LightmapLayout &layout, uint64_t sourceversion, bool retained = false)
        {
            output.fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            output.pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            output.deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            if(!output.fencesync || !output.pollsync || !output.deletesync || !glMapBufferRange_ || !glUnmapBuffer_) return false;
            if(!lightmapsidecarpath(output.path, sourceversion ? pairedextensions[0] : "lmap")) return false;
            formatstring(output.temporary, "%s.%llu.tmp", output.path, (unsigned long long)SDL_GetPerformanceCounter());
            path(output.path);
            path(output.temporary);
            output.file.reset(openfile(output.temporary, "wb"));
            if(!output.file) return false;
            copystring(output.source, findfile(output.temporary, "wb"));
            copystring(output.destination, findfile(output.path, "wb"));
            glGenBuffers_(1, &output.buffer);
            if(!output.buffer) return false;
            if(!sourceversion) return writeheader(*output.file, layout);
            output.sourceversion = sourceversion;
            output.key = hashseed;
            output.retained = retained;
            const uint64_t layoutkey = retained ? 0 : cachelayoutkey(layout);
            output.embedprobes = probes::canwritebake(sourceversion);
            const bool skydirty = retained ? sky.previousdirty : sky.dirty;
            const bool gidirty = retained ? gi.previousdirty : gi.dirty;
            const uint dirty = output.embedprobes ? uint(skydirty) | (uint(gidirty) << 1) : uint(skydirty || gidirty);
            const float intensity = fullstage == FullBake::Saving ? max(0.0f, sky.skyintensity) : lightmapskydisplayintensity();
            const bool header = output.file->putstring("SAGI") && output.file->putlil(output.embedprobes ? probessidecarversion : sidecarversion) &&
                   output.file->putlil(lightmapsidecarcrc()) &&
                   output.file->putlil(uint(layoutkey)) && output.file->putlil(uint(layoutkey >> 32)) &&
                   output.file->putlil(uint(layout.size)) && output.file->putlil(uint(layout.pages.size())) &&
                   output.file->putlil(layout.density) && output.file->putlil(uint(layout.padding));
            return header && (retained ? writemapping(*output.file, retainedlightmapmapping(), dirty, intensity) :
                              writemapping(*output.file, capturelightmapmapping(layout), dirty, intensity));
        }

        bool writeexportpage(Export &output, const ushort *pixels, size_t components)
        {
            const size_t bytes = components*sizeof(ushort);
            if(islittleendian())
            {
                if(output.sourceversion) output.key = hashbytes(output.key, pixels, bytes);
                return output.file->write(pixels, bytes) == bytes;
            }
            std::vector<ushort> little(pixels, pixels + components);
            lilswap(little.data(), components);
            if(output.sourceversion) output.key = hashbytes(output.key, little.data(), bytes);
            return output.file->write(little.data(), bytes) == bytes;
        }

        bool savepage(Export &output, const LightmapLayout &layout)
        {
            const size_t components = size_t(layout.size)*layout.size*4, bytes = components*sizeof(ushort);
            const uint page = output.page % uint(layout.pages.size());
            const BakeSignal signal = output.page < layout.pages.size() ? SKY_BAKE : INDIRECT_BAKE;
            GLuint textureid = output.sourceversion ? probebakedtexture(signal, page) : bakedtexture(signal, page);
            if(output.retained)
            {
                const auto &textures = bake(signal).previousdisplay;
                textureid = page < textures.size() ? (textures[page][1] ? textures[page][1] : textures[page][0]) : 0;
            }
            if(!textureid)
            {
                if(!output.retained && layout.pages[page].valid) return false;
                const std::vector<ushort> empty(components, 0);
                ++output.page;
                return writeexportpage(output, empty.data(), components);
            }
            GLint pack;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, output.buffer);
            bool success = true;
            if(output.fence)
            {
                const GLenum state = output.pollsync(output.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                if(state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED)
                {
                    const ushort *pixels = static_cast<const ushort *>(glMapBufferRange_(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
                    if(pixels)
                    {
                        success = writeexportpage(output, pixels, components);
                        success = (glUnmapBuffer_(GL_PIXEL_PACK_BUFFER) != GL_FALSE) && success;
                    }
                    else success = false;
                    output.deletesync(output.fence);
                    output.fence = nullptr;
                    ++output.page;
                }
                else success = state == GL_TIMEOUT_EXPIRED;
            }
            else
            {
                GLint texture;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
                glBindTexture(GL_TEXTURE_2D, textureid);
                glBufferData_(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
                const GLenum settings[] = { GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES, GL_PACK_ALIGNMENT };
                GLint previous[sizeof(settings)/sizeof(*settings)];
                loopi(sizeof(settings)/sizeof(*settings))
                {
                    glGetIntegerv(settings[i], &previous[i]);
                    glPixelStorei(settings[i], i == 4 ? 4 : 0);
                }
                glMemoryBarrier_(GL_TEXTURE_UPDATE_BARRIER_BIT);
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
                success = glGetError() == GL_NO_ERROR;
                if(success) output.fence = output.fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                loopi(sizeof(settings)/sizeof(*settings)) glPixelStorei(settings[i], previous[i]);
                glBindTexture(GL_TEXTURE_2D, texture);
                success = success && output.fence;
            }
            glBindBuffer_(GL_PIXEL_PACK_BUFFER, pack);
            return success;
        }

        void Bake::status() const
        {
            const LightmapLayout &layout = lightmaplayout();
            if(restored)
            {
                conoutf("%s loaded from the map sidecar (%u atlas pages).", name(), uint(layout.pages.size()));
                return;
            }
            uint64_t processed = 0, finished = 0, samples = 0, bytes = 0, zeroirradiance = 0;
            std::array<uint64_t, 4> work = {}, paths = {}, rayevents = {};
            double rayattempts = 0, firsthits = 0, sumdistance = 0;
            float maxdisplacement = 0;
            if(submittedpages)
            {
                GLint buffer;
                glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &buffer);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                std::vector<Moments> history;
                for(uint i = 0; i < pages.size(); ++i)
                {
                    const Page &page = pages[i];
                    if(!page.history) continue;
                    history.resize(layout.pages[i].valid);
                    glBindBuffer_(GL_COPY_READ_BUFFER, page.history);
                    glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, history.size()*sizeof(Moments), history.data());
                    bytes += history.size()*sizeof(Moments) + size_t(layout.size)*layout.size*(page.filtered ? 32 : 24);
                    for(const Moments &texel : history)
                    {
                        const uint count = uint(texel.mean.w);
                        processed += count > 0;
                        zeroirradiance += count > 0 && texel.mean.x == 0 && texel.mean.y == 0 && texel.mean.z == 0;
                        finished += count >= uint(sampletarget()) || (adapt() && texel.variance.w > 0);
                        samples += count;
                        loopj(4)
                        {
                            work[j] += texel.work[j];
                            paths[j] += texel.paths[j];
                            rayevents[j] += texel.rayevents[j];
                        }
                        sumdistance += texel.raymetrics.x;
                        firsthits += texel.raymetrics.y;
                        maxdisplacement = max(maxdisplacement, texel.raymetrics.z);
                        rayattempts += texel.raymetrics.w;
                    }
                }
                glBindBuffer_(GL_COPY_READ_BUFFER, buffer);
            }
            uint64_t shared = size_t(scratchcount)*sizeof(BatchTexel) + (dummy ? size_t(tracewidth)*traceheight*4 : 0);
            if(filterguides) shared += layout.texels.size()*(sizeof(LightmapFilterGuide) + 4*sizeof(vec4));
            if(filterchanges) bytes += (layout.texels.size() + layout.triangles.size())*sizeof(uint);
            shared += ::renderer::lighting::gi::lightmapbakeproposalbytes();
            for(const Placement &page : placements) shared += page.pixelcount*sizeof(Pixel);
            if(pending) bytes += completionwords*sizeof(uint);
            if(readback) bytes += completionwords*sizeof(uint);
            if(!indirect() && output.buffer) bytes += size_t(layout.size)*layout.size*8;
            for(const auto &textures : previousdisplay)
                bytes += size_t(layout.size)*layout.size*8*((textures[0] != 0) + (textures[1] != 0));

            const size_t valid = layout.texels.size();
            const char *states[] = { "idle", "running", "paused", "cancelled", "complete" };
            conoutf("%s %s: %llu/%llu initialized, %llu pending, %llu converged or capped (%.2f%%), %u/%u pages touched", name(),
                    states[bakestate], (unsigned long long)processed, (unsigned long long)valid, (unsigned long long)(valid - finished),
                    (unsigned long long)finished, valid ? 100.0*finished/valid : 0, submittedpages, uint(layout.pages.size()));
            conoutf("%llu valid texels with zero accumulated samples, %llu sampled texels with zero irradiance",
                    (unsigned long long)(valid - processed), (unsigned long long)zeroirradiance);
            conoutf("%llu samples, %.2f per texel, %llu invalid samples, %.0f samples/s, %llu GPU payload bytes (+%llu shared)",
                    (unsigned long long)samples, valid ? double(samples)/valid : 0, (unsigned long long)work[1],
                    seconds > 0 ? samples/seconds : 0, (unsigned long long)bytes, (unsigned long long)shared);
            if(indirect())
                conoutf("%llu instrumented samples: %llu generated paths, %llu ClosestHit, %llu AnyHit, %.2f mean hits/path, %llu roulette exits",
                        (unsigned long long)paths[2], (unsigned long long)work[3], (unsigned long long)work[2], (unsigned long long)work[0],
                        work[3] ? double(paths[0])/work[3] : 0, (unsigned long long)paths[1]);
            else conoutf("%llu Sky visibility queries", (unsigned long long)work[0]);
            if(rayattempts > 0)
            {
                conoutf("Ray origins: %.0f diagnostic attempts, %llu suspect origins, %llu hemisphere violations, %llu near hits, %llu self hits",
                        rayattempts, (unsigned long long)rayevents[3], (unsigned long long)rayevents[0],
                        (unsigned long long)rayevents[1], (unsigned long long)rayevents[2]);
                conoutf("First hits %.0f, mean distance %.8g, max origin displacement %.8g", firsthits,
                        sumdistance/max(firsthits, 1.0), maxdisplacement);
            }
            if(confirmedexhausted) conoutf("%u texels exhausted their invalid-sample retries.", confirmedexhausted);
            if(*waiting) conoutf("%s %s.", name(), waiting);
        }

        void releaseplacement()
        {
            for(const Placement &page : placements)
            {
                if(page.pixels) glDeleteBuffers_(1, &page.pixels);
                if(page.gpupadding) glDeleteBuffers_(1, &page.gpupadding);
            }
            placements.clear();
            releasefiltergeometry();
        }

        void releasescratch()
        {
            if(filterticket) cancelcomputeprogram(filterticket);
            if(filterprogram) glDeleteProgram_(filterprogram);
            filterprogram = filterticket = 0;
            filtershaderfailed = false;
            loopi(UPDATE_STAGES)
            {
                if(programtickets[i]) cancelcomputeprogram(programtickets[i]);
                if(updateprograms[i]) glDeleteProgram_(updateprograms[i]);
                updateprograms[i] = 0;
            }
            if(tracefbo) glDeleteFramebuffers_(1, &tracefbo);
            if(dummy) glDeleteRenderbuffers_(1, &dummy);
            if(batchbuffer) glDeleteBuffers_(1, &batchbuffer);
            tracefbo = dummy = batchbuffer = scratchcount = 0;
            failedprogram = failedsparseprogram = false;
            std::vector<BatchTexel>().swap(receivers);
        }

        void clear(Bake &job)
        {
            previousdisplayprobes = 0;
            job.resetpages();
            job.haveenvironment = job.dirty = false;
            job.waiting = "";
            job.stop(IDLE);
            if(sky.bakestate == IDLE && gi.bakestate == IDLE)
            {
                releaseplacement();
                releasescratch();
            }
        }

        void inspectbaketexel(const Bake &job, int page, int x, int y)
        {
            const LightmapLayout &layout = lightmaplayout();
            if(page >= 0 && size_t(page) < job.pages.size() && job.pages[page].history && x >= 0 && y >= 0 && x < layout.size && y < layout.size)
            {
                size_t index = 0;
                for(uint id : placements[page].charts)
                {
                    const LightmapChart &chart = layout.charts[id];
                    for(size_t i = 0; i < chart.texels; ++i, ++index)
                    {
                        const LightmapTexel &texel = layout.texels[chart.firsttexel + i];
                        if(chart.atlas.x + texel.x != x || chart.atlas.y + texel.y != y) continue;
                        Moments history;
                        GLint previous;
                        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                        glBindBuffer_(GL_COPY_READ_BUFFER, job.pages[page].history);
                        glGetBufferSubData_(GL_COPY_READ_BUFFER, index*sizeof(Moments), sizeof(history), &history);
                        glBindBuffer_(GL_COPY_READ_BUFFER, previous);
                        const LightmapReceiver receiver = lightmapreceiver(layout.triangles[texel.triangle], texel.triangle, texel.weights);
                        const float count = history.mean.w;
                        const float variance = count > 1 ? max(history.variance.x, 0.0f)/(count - 1) : 0;
                        conoutf("%s %d/%d/%d: E/pi (%.8g %.8g %.8g), %u samples, variance %.8g, standard error %.8g, adaptive %d",
                                job.name(), page, x, y, history.mean.x, history.mean.y, history.mean.z, uint(count), variance,
                                sqrtf(variance/max(count, 1.0f)), history.variance.w > 0);
                        conoutf("Chart %u, reference triangle %u", id, texel.triangle);
                        conoutf("Reference position %.8g %.8g %.8g, geometric normal %.6g %.6g %.6g, shading normal %.6g %.6g %.6g",
                                receiver.position.x, receiver.position.y, receiver.position.z,
                                receiver.geometric.x, receiver.geometric.y, receiver.geometric.z,
                                receiver.shading.x, receiver.shading.y, receiver.shading.z);
                        conoutf("Sampling normal %.6g %.6g %.6g", receiver.sampling.x, receiver.sampling.y, receiver.sampling.z);
                        if(history.raymetrics.w > 0)
                        {
                            conoutf("Ray diagnostics: %u suspect origins, %u hemisphere violations, %u near hits, %u self hits, %u rejects",
                                    history.rayevents[3], history.rayevents[0], history.rayevents[1], history.rayevents[2], history.work[1]);
                            conoutf("First hits %.0f, mean distance %.8g, max origin displacement %.8g", history.raymetrics.y,
                                    history.raymetrics.x/max(history.raymetrics.y, 1.0f), history.raymetrics.z);
                        }
                        return;
                    }
                }
            }
            conoutf("%s has no physical receiver at atlas page %d, texel (%d, %d).", job.name(), page, x, y);
        }

        ICOMMAND(skybakestatus, "", (), sky.status());
        ICOMMAND(skybaketexel, "iii", (int *page, int *x, int *y), inspectbaketexel(sky, *page, *x, *y));
        ICOMMAND(bakelightmaps, "", (), startfullbake());
        ICOMMAND(bakesky, "", (), startbake(sky));
        ICOMMAND(resumeskybake, "", (), startbake(sky, true));
        ICOMMAND(pauseskybake, "", (), { if(sky.bakestate == RUNNING) { sky.waiting = ""; sky.stop(PAUSED); } });
        ICOMMAND(cancelskybake, "", (),
        {
            if(fullbakeactive()) cancelfullbake("cancelled by the editor");
            else if(sky.bakestate == RUNNING || sky.bakestate == PAUSED) sky.stop(CANCELLED);
        });
        ICOMMAND(clearskybake, "", (), { if(!fullbakeactive()) clear(sky); });
        ICOMMAND(saveskybake, "", (),
        {
            if(sky.bakestate == COMPLETE && !sky.sparse) written = failedsave = false;
            else conoutf("Finish the sky bake before saving its atlas.");
        });
        ICOMMAND(gibakestatus, "", (), gi.status());
        ICOMMAND(gibaketexel, "iii", (int *page, int *x, int *y), inspectbaketexel(gi, *page, *x, *y));
        ICOMMAND(bakegi, "", (), startfullbake());
        ICOMMAND(bakegilightmaps, "", (), startbake(gi));
        ICOMMAND(cancelbakegi, "", (), cancelfullbake("cancelled by the editor"));
        ICOMMAND(resumegibake, "", (), startbake(gi, true));
        ICOMMAND(pausegibake, "", (), { if(gi.bakestate == RUNNING) { gi.waiting = ""; gi.stop(PAUSED); } });
        ICOMMAND(cancelgibake, "", (),
        {
            if(fullbakeactive()) cancelfullbake("cancelled by the editor");
            else if(gi.bakestate == RUNNING || gi.bakestate == PAUSED) gi.stop(CANCELLED);
        });
        ICOMMAND(cleargibake, "", (), { if(!fullbakeactive()) clear(gi); });

        void Bake::wait(const char *reason)
        {
            if(!strcmp(waiting, reason)) return;
            waiting = reason;
            if(*waiting) conoutf("%s %s.", name(), waiting);
        }

        bool Bake::environment(const BakeEnvironment &key, bool automatic)
        {
            if(haveenvironment && previous.key() != key.key())
            {
                if(fullbakeactive())
                {
                    stop(CANCELLED);
                    wait("bake inputs changed");
                    return false;
                }
                resetpages(true);
                if(bakestate == COMPLETE) stop(CANCELLED);
                wait("restarted sampling after a change to the bake inputs");
            }
            previous = key;
            haveenvironment = true;
            if(bakestate != RUNNING && !automatic) return false;

            const int minimum = indirect() ? gibakeadaptiveminsamples : 64;
            const float abs = indirect() ? gibakeadaptiveabsolute : 0.0001f, rel = indirect() ? gibakeadaptivethreshold : 0.05f;
            const int period = indirect() ? gibakeadaptiveresample : 0;
            const bool convergencechange = adaptive != adapt() || minSamples != minimum || absolute != abs || relative != rel;
            if(target != sampletarget() || convergencechange || resample != period)
            {
                endpoll();
                if(visible.stage == VisibleWork::SELECTING || visible.stage == VisibleWork::READY) visible.release();
                if(!indirect())
                {
                    output.close(true);
                    written = failedsave = false;
                }
                currentpage = firsttexel = sweep = 0;
                sweeptexels = 0;
                swept = false;
                retry |= confirmedexhausted != 0;
                confirmedpending = ~0u;
                confirmedexhausted = 0;
                confirmedsamples = 0;
                target = sampletarget();
                adaptive = adapt();
                minSamples = minimum;
                absolute = abs;
                relative = rel;
                resample = period;
                sweepsamples = stallSweeps = 0;
                probe |= indirect() && convergencechange;
            }
            return true;
        }

        void Bake::pollvisible()
        {
            const bool finishing = visible.stage == VisibleWork::FINISHING;
            if(!visible.poll() || !finishing) return;
            if(visible.stats[28]) wait("missed fragments in the on-demand trace");
            visible.completed += visible.stats[21];
            visible.closest += visible.stats[23];
            visible.any += visible.stats[24];
            visible.paths += visible.stats[25];
            visible.attempts += visible.stats[27];
            if(!visible.stats[20]) return;

            visible.accepted += visible.stats[20];
            pages[visible.page].sparsepending = true;
            sparse = true;
        }

        bool Bake::selectvisible(int paths)
        {
            pollvisible();
            if(paths <= 0 || restored || visiblepages.empty()) return false;
            const uint samples = uint(min(paths, indirect() ? gibakesamplesperpass : skybakesamplesperpass));
            const uint limit = uint(min(min(indirect() ? gibakebatchsize : skybakebatchsize, maxbatch), paths/int(samples)));
            if(visible.stage == VisibleWork::READY)
            {
                if(visible.count <= limit && !lightmapscheduleonly)
                {
                    visible.samples = samples;
                    return true;
                }
                visible.stage = VisibleWork::EMPTY;
            }
            if(visible.stage != VisibleWork::EMPTY || visibilityphase) return false;
            if(!preparesync() || !::renderer::lighting::gi::preparelightmapbakeshaders() ||
               !visibilityprogram(visibilityschedule, visibilityscheduleticket, visibilityschedulefailed, "Visible bake scheduling",
                                  "lightmapondemandschedule", "sauerract/config/glsl/raytracing/baking/ondemand.cfg") ||
               !prepareupdates(true))
            {
                wait(visibilityschedulefailed || failedsparseprogram ? "could not prepare on-demand shaders" : "is preparing on-demand shaders");
                return false;
            }

            const LightmapLayout &layout = lightmaplayout();
            if(visible.iterations.size() != visiblepages.size()) visible.iterations.resize(visiblepages.size());
            const uint pagecount = uint(visiblepages.size());
            uint page = pagecount;
            for(uint i = 0; i < pagecount; ++i)
            {
                const uint candidate = (visible.cursor + i)%pagecount;
                if(visiblepages[candidate].buffer && visiblepages[candidate].frame == visibilityframe - 1 && layout.pages[candidate].valid)
                {
                    page = candidate;
                    break;
                }
            }
            if(page == pagecount) return false;
            visible.cursor = (page + 1)%pagecount;
            visible.page = page;
            const uint valid = uint(layout.pages[page].valid);
            visible.batchlimit = min(limit, valid);

            const BatchBindings bindings;
            const BufferBinding requests(0), history(2), work(6), buckets(7);
            prepareplacements(layout);
            if(pages.empty()) pages.resize(layout.pages.size());
            if(!visible.allocate(visible.batchlimit) || !preparepage(signal, page, layout, pages[page]))
            {
                wait("could not allocate on-demand scheduling storage");
                return false;
            }
            GLint indirectbuffer;
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &indirectbuffer);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, visible.gpu);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, visiblepages[page].buffer);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, pages[page].history);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6, visible.gpu);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 7, visible.buckets);
            glUseProgram_(visibilityschedule);
            const GLint location = glGetUniformLocation_(visibilityschedule, "onDemandSelection");
            VisibleWork::PageCursor &cursor = visible.iterations[page];
            const uint iteration = cursor.visits++;
            const int fair = iteration%8 == 5 ? int(cursor.fair) : -1;
            if(fair >= 0) cursor.fair = (cursor.fair + visible.batchlimit)%valid;
            glUniform1i_(glGetUniformLocation_(visibilityschedule, "onDemandFairStart"), fair);
            glUniform4i_(glGetUniformLocation_(visibilityschedule, "bakeVisibility"), layout.size, valid, 0, 0);
            glUniform4i_(glGetUniformLocation_(visibilityschedule, "skyBakeBatch"), 0, 0, 0, target);
            glUniform1i_(glGetUniformLocation_(visibilityschedule, "skyBakeAdaptive"), adaptive);
            glUniform3f_(glGetUniformLocation_(visibilityschedule, "skyBakeThresholds"), minSamples, absolute, relative);
            {
                profiling::Scope timer(profiling::LIGHTMAP_SCHEDULE);
                glUniform4i_(location, 0, visible.batchlimit, iteration, lightmapvisibilitystats);
                glDispatchCompute_(1, 1, 1);
                glMemoryBarrier_(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
                glUniform4i_(location, 1, visible.batchlimit, iteration, lightmapvisibilitystats);
                glDispatchComputeIndirect_(0);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            }
            {
                profiling::Scope timer(profiling::LIGHTMAP_COMPACT);
                glUniform4i_(location, 2, visible.batchlimit, iteration, lightmapvisibilitystats);
                glDispatchCompute_(1, 1, 1);
                glMemoryBarrier_(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
                glUniform4i_(location, 3, visible.batchlimit, iteration, lightmapvisibilitystats);
                glDispatchComputeIndirect_(0);
                glMemoryBarrier_(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            }
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, indirectbuffer);
            if(!visible.started) visible.started = totalmillis;
            if(!visible.copy(false)) wait("could not queue asynchronous receiver staging");
            return false;
        }

        void Bake::sparsebatch(Shader &trace)
        {
            if(visible.stage != VisibleWork::READY) return;
            const LightmapLayout &layout = lightmaplayout();
            const uint index = visible.page, count = visible.count;
            Placement &placement = placements[index];
            Page &page = pages[index];
            const BatchBindings bindings;
            const BufferBinding history(2), batch(3), dirty(5), work(6);
            {
                LightmapProfile timer(pass(profiling::SKYBAKE_RECEIVERS));
                if(!prepareplacement(layout.pages[index], layout, placement) || !preparetracefbo() ||
                   (!placement.gpupadding && !upload(placement.gpupadding, placement.paddingends.size()*sizeof(uint),
                                                    placement.paddingends.data(), GL_STATIC_DRAW)) ||
                   (!page.sparsedirty && !upload(page.sparsedirty, layout.pages[index].valid*sizeof(uint),
                                               std::vector<uint>(layout.pages[index].valid, 0).data(), GL_DYNAMIC_COPY)))
                {
                    wait("could not allocate on-demand bake storage");
                    visible.stage = VisibleWork::EMPTY;
                    return;
                }
                receivers.clear();
                receivers.reserve(count);
                for(uint i = 0; i < count; ++i)
                {
                    const uint id = visible.items[2*i];
                    const auto end = std::upper_bound(placement.chartends.begin(), placement.chartends.end(), id);
                    if(end == placement.chartends.end())
                    {
                        wait("received a texel outside the scheduled atlas page");
                        visible.stage = VisibleWork::EMPTY;
                        return;
                    }
                    const size_t chart = end - placement.chartends.begin();
                    const uint base = chart ? placement.chartends[chart - 1] : 0;
                    reconstructreceiver(layout, layout.charts[placement.charts[chart]], id - base, visible.items[2*i + 1]);
                }
            }
            if(!upload(batchbuffer, count*sizeof(BatchTexel), receivers.data(), GL_STREAM_DRAW))
            {
                wait("could not upload the selected bake receivers");
                visible.stage = VisibleWork::EMPTY;
                return;
            }
            scratchcount = count;
            GLint olddispatch, olddraw;
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &olddispatch);
            glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &olddraw);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, visible.gpu);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, page.history);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, batchbuffer);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, page.sparsedirty);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6, visible.gpu);
            const auto update = [&](UpdateStage stage, profiling::Pass pass)
            {
                const GLuint program = updateprograms[stage];
                glUseProgram_(program);
                glUniform4i_(glGetUniformLocation_(program, "skyBakeBatch"), 0, count, visible.samples, target);
                glUniform1i_(glGetUniformLocation_(program, "skyBakeAdaptive"), adaptive);
                glUniform3f_(glGetUniformLocation_(program, "skyBakeThresholds"), minSamples, absolute, relative);
                glUniform1i_(glGetUniformLocation_(program, "bakeSparseDiagnostics"), lightmapvisibilitystats);
                profiling::Scope timer(pass);
                glDispatchComputeIndirect_(gathercommand);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            };
            update(SPARSE_GATHER, profiling::LIGHTMAP_VISIBLE_ACCUMULATE);
            const uint rows = (count + tracewidth - 1)/tracewidth;
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
            glViewport(0, 0, tracewidth, rows);
            glUseProgram_(trace.program);
            trace.set();
            glUniform4i_(glGetUniformLocation_(trace.program, "skyBakeBatch"), 0, count, visible.samples, target);
            glUniform1ui_(glGetUniformLocation_(trace.program, "bakeTraceWidth"), tracewidth);
            LOCALPARAMF(bakeTraceRows, float(rows));
            LOCALPARAMI(bakeRetry, 0);
            LOCALPARAMI(skyBakeAdaptive, 0);
            LOCALPARAMI(giBakeProbe, 0, 0, 0);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, visible.gpu);
            {
                profiling::Scope timer(indirect() ? profiling::LIGHTMAP_VISIBLE_GI_TRACE : profiling::LIGHTMAP_VISIBLE_SKY_TRACE);
                glDrawArraysIndirect_(GL_TRIANGLE_STRIP, reinterpret_cast<const void *>(uintptr_t(drawcommand)));
            }
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            update(SPARSE_MERGE, profiling::LIGHTMAP_VISIBLE_ACCUMULATE);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, olddraw);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, olddispatch);
            if(!sparse && !compatibleprobes) compatibleprobes = lightmapprobesource();
            if(pairedoutput.file) pairedoutput.close(true);
            if(!indirect() && output.file) output.close(true);
            if(!visible.copy(true)) wait("could not queue on-demand publication feedback");
            else wait("");
        }

        void Bake::batch(Shader &trace)
        {
            const LightmapLayout &layout = lightmaplayout();
            if(!layout.size) return;
            if(layout.texels.empty())
            {
                wait("found no lightmap receivers");
                stop(CANCELLED);
                return;
            }
            if(!prepareupdates())
            {
                wait(failedprogram ? "could not compile the atlas update program" : "is preparing the atlas update program");
                if(failedprogram) stop(PAUSED);
                return;
            }
            prepareplacements(layout);
            if(pages.empty()) pages.resize(layout.pages.size());
            while(currentpage < pages.size() && placements[currentpage].charts.empty()) ++currentpage;

            if(currentpage == pages.size())
            {
                if(!fence)
                {
                    GLint source, destination;
                    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &source);
                    glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &destination);
                    glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                    glBindBuffer_(GL_COPY_READ_BUFFER, pending);
                    glBindBuffer_(GL_COPY_WRITE_BUFFER, readback);
                    glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, completionwords*sizeof(uint));
                    glBindBuffer_(GL_COPY_WRITE_BUFFER, destination);
                    glBindBuffer_(GL_COPY_READ_BUFFER, source);
                    fence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                    if(fence) return;
                    wait("could not create the completion fence");
                    stop(PAUSED);
                    return;
                }
                const GLenum fenceState = pollsync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                if(fenceState == GL_TIMEOUT_EXPIRED) return;

                uint remaining = 0, outcome = 0, visited = 0, exhausted = 0;
                bool read = false;
                if(fenceState != GL_WAIT_FAILED)
                {
                    GLint previous;
                    glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
                    glBindBuffer_(GL_COPY_READ_BUFFER, readback);
                    const uint *result = static_cast<const uint *>(glMapBufferRange_(
                        GL_COPY_READ_BUFFER, 0, completionwords*sizeof(uint), GL_MAP_READ_BIT));
                    if(result)
                    {
                        remaining = result[0];
                        outcome = result[1];
                        confirmedsamples = uint64_t(result[2]) | (uint64_t(result[3]) << 32);
                        visited = result[4];
                        exhausted = result[5];
                        read = glUnmapBuffer_(GL_COPY_READ_BUFFER) != GL_FALSE;
                    }
                    glBindBuffer_(GL_COPY_READ_BUFFER, previous);
                }
                endpoll();
                currentpage = firsttexel = 0;
                const size_t submitted = sweeptexels;
                sweeptexels = 0;

                if(!read || submitted != layout.texels.size() || visited != submitted || (outcome & 4u))
                {
                    conoutf(CON_ERROR, "%s coverage: %u GPU visits, %llu submitted, %llu layout texels (GPU flags 0x%X).", name(), visited,
                            (unsigned long long)submitted, (unsigned long long)layout.texels.size(), outcome);
                    wait(!read ? "could not read GPU completion" :
                         visited != submitted || submitted != layout.texels.size() ? "incomplete sweep coverage" : "trace missed submitted texels");
                    stop(PAUSED);
                    return;
                }
                confirmedpending = remaining + exhausted;
                confirmedexhausted = exhausted;
                retry = false;
                swept = true;
                if(!remaining)
                {
                    if(exhausted)
                    {
                        conoutf(CON_WARN, "%s: %u texels still below target after repeated invalid samples.", name(), exhausted);
                        wait("paused at rejected texels");
                        stop(PAUSED);
                        return;
                    }
                    const uint64_t required = uint64_t(layout.texels.size())*(adaptive ? 1 : target);
                    if(confirmedsamples < required)
                    {
                        wait("GPU completion reported fewer accepted samples than required");
                        stop(PAUSED);
                        return;
                    }
                    probe = sparse = false;
                    filterpending |= denoiseiterations() != 0;
                    stop(COMPLETE);
                    conoutf("%s", indirect() ? "GI bake complete." : "Sky bake complete. Saving HDR atlas.");
                    return;
                }
                stallSweeps = outcome & 2u ? 0 : stallSweeps + 1;
                if(stallSweeps >= 64)
                {
                    wait("paused after 64 sweeps without sample progress");
                    stop(PAUSED);
                    return;
                }
                sweepsamples = 0;
                ++sweep;
                probe = false;
                return;
            }

            const Uint64 started = SDL_GetPerformanceCounter();
            swept = false;
            const GLint tracebatch = glGetUniformLocation_(trace.program, "skyBakeBatch");
            const GLint tracecolumns = glGetUniformLocation_(trace.program, "bakeTraceWidth");
            if(tracebatch < 0 || tracecolumns < 0)
            {
                wait("trace shader is missing its batch uniforms");
                stop(PAUSED);
                return;
            }
            const BatchBindings bindings;
            const BufferBinding history(2), batch(3), pixels(4), completion(5);
            Page &page = pages[currentpage];
            Placement &placement = placements[currentpage];
            const uint valid = uint(layout.pages[currentpage].valid);
            if(!sweepsamples) sweepsamples = indirect() ? gibakesamplesperpass : skybakesamplesperpass;
            int limit = min(indirect() ? gibakebatchsize : skybakebatchsize, maxbatch);
            if(indirect())
            {
                // Bound the first-bounce light scan per dispatch when a map has many analytic lights.
                constexpr int lightchecksperbatch = 16*maxbatch;
                const int64_t checkspertexel = max(int64_t(1), int64_t(lightstorage().staticcount)*sweepsamples);
                const int lightlimit = max(1, int(lightchecksperbatch/checkspertexel));
                limit = min(limit, lightlimit);
            }
            const uint count = min(uint(limit), valid - firsttexel);
            if(!pending)
            {
                const uint zero[completionwords] = {};
                if(!preparesync() || !upload(pending, sizeof(zero), zero, GL_DYNAMIC_COPY) ||
                   !upload(readback, sizeof(zero), nullptr, GL_STREAM_READ))
                {
                    wait("could not allocate asynchronous convergence tracking");
                    endpoll();
                    stop(PAUSED);
                    return;
                }
            }
            {
                LightmapProfile timer(pass(profiling::SKYBAKE_RECEIVERS));
                if(!prepareplacement(layout.pages[currentpage], layout, placement) ||
                   !preparepage(signal, currentpage, layout, page) || !preparetracefbo())
                {
                    wait("could not allocate GPU resources for this page");
                    stop(PAUSED);
                    return;
                }
                reconstruct(layout, placement, firsttexel, count, sweep);
            }
            if(!upload(batchbuffer, count*sizeof(BatchTexel), receivers.data(), GL_STREAM_DRAW))
            {
                scratchcount = 0;
                wait("could not allocate the GPU batch buffer");
                stop(PAUSED);
                return;
            }
            scratchcount = count;
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, page.history);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, batchbuffer);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placement.pixels);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, pending);
            const GLuint gather = updateprograms[GATHER];
            glUseProgram_(gather);
            glUniform4i_(glGetUniformLocation_(gather, "skyBakeBatch"), firsttexel, count, sweepsamples, target);
            dispatch(gather, 0, count, pass(profiling::SKYBAKE_ACCUMULATE));
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, tracefbo);
            glViewport(0, 0, tracewidth, (count + tracewidth - 1)/tracewidth);
            // The raw compute bind does not change Shader's cached fragment program.
            glUseProgram_(trace.program);
            trace.set();
            glUniform4i_(tracebatch, firsttexel, count, sweepsamples, target);
            glUniform1ui_(tracecolumns, tracewidth);
            LOCALPARAMI(bakeRetry, retry);
            LOCALPARAMI(skyBakeAdaptive, adaptive);
            LOCALPARAMI(giBakeProbe, sweep, resample, probe);
            {
                profiling::Scope timer(pass(profiling::SKYBAKE_TRACE));
                screenquad();
            }
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            const GLuint merge = updateprograms[MERGE];
            glUseProgram_(merge);
            glUniform4i_(glGetUniformLocation_(merge, "skyBakeBatch"), firsttexel, count, sweepsamples, target);
            glUniform1i_(glGetUniformLocation_(merge, "skyBakeAdaptive"), adaptive);
            glUniform1i_(glGetUniformLocation_(merge, "bakeRetry"), retry);
            glUniform3f_(glGetUniformLocation_(merge, "skyBakeThresholds"), minSamples, absolute, relative);
            dispatch(merge, 0, count, pass(profiling::SKYBAKE_ACCUMULATE));
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            if(const GLenum error = glGetError())
            {
                conoutf(CON_ERROR, "%s: OpenGL error 0x%X during trace or atlas update.", name(), uint(error));
                wait("paused after an OpenGL error during the batch");
                endpoll();
                currentpage = firsttexel = 0;
                sweeptexels = 0;
                stop(PAUSED);
                return;
            }
            submittedpages = max(submittedpages, currentpage + 1);
            page.dirtyfirst = min(page.dirtyfirst, firsttexel);
            page.dirtyend = max(page.dirtyend, firsttexel + count);
            firsttexel += count;
            sweeptexels += count;
            if(firsttexel == valid)
            {
                ++currentpage;
                firsttexel = 0;
            }
            if(lastsubmit) seconds += double(started - lastsubmit)/SDL_GetPerformanceFrequency();
            lastsubmit = started;
            wait("");
        }

        void Bake::publishvisible()
        {
            if(!sparse || bakestate == RUNNING || visible.stage == VisibleWork::FINISHING) return;
            const LightmapLayout &layout = lightmaplayout();
            const GLuint program = updateprograms[SPARSE_PUBLISH];
            if(!program) return;
            for(uint index = 0; index < pages.size(); ++index)
            {
                Page &page = pages[index];
                if(!page.sparsepending) continue;
                const BatchBindings bindings;
                const BufferBinding history(2), pixels(4), dirty(5), padding(7);
                const Placement &placement = placements[index];
                const uint valid = uint(layout.pages[index].valid);
                glUseProgram_(program);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, page.history);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placement.pixels);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, page.sparsedirty);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 7, placement.gpupadding);
                glBindImageTexture_(0, bakedtexture(signal, index), 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                glBindImageTexture_(1, page.stats, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
                glUniform1ui_(glGetUniformLocation_(program, "bakeSparseValid"), valid);
                dispatch(program, 0, valid, profiling::LIGHTMAP_VISIBLE_ATLAS);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT |
                                 GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
                page.published = true;
                page.sparsepending = false;
                if(!indirect() && skyintensity < 0) skyintensity = gibakeskyintensity();
                lastpublish = max(1, totalmillis);
                publication = ++publicationrevision;
                filterpending |= denoiseiterations() != 0;
            }
        }

        void Bake::publish(bool preview)
        {
            // The live view can show partial sweeps. Final publication still requires confirmed completion.
            if(publicationfailed || (!swept && !preview)) return;
            const GLuint program = updateprograms[PUBLISH];
            if(!program) return;
            swept = false;
            const LightmapLayout &layout = lightmaplayout();
            for(uint index = 0; index < submittedpages; ++index)
            {
                Page &page = pages[index];
                if(page.dirtyfirst >= page.dirtyend) continue;
                for(GLenum error; (error = glGetError()) != GL_NO_ERROR;) if(glerr) glerror(__FILE__, __LINE__, error);
                const BatchBindings bindings;
                const BufferBinding history(2), pixels(4);
                const Placement &placement = placements[index];
                const uint valid = uint(layout.pages[index].valid);
                glUseProgram_(program);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, page.history);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placement.pixels);
                glBindImageTexture_(0, bakedtexture(signal, index), 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                glBindImageTexture_(1, page.stats, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
                dispatch(program, page.dirtyfirst, page.dirtyend - page.dirtyfirst, pass(profiling::SKYBAKE_ATLAS));
                const uint firstpadding = placement.paddingends[page.dirtyfirst], endpadding = placement.paddingends[page.dirtyend];
                dispatch(program, valid + firstpadding, endpadding - firstpadding, pass(profiling::SKYBAKE_PADDING));
                glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
                if(const GLenum error = glGetError())
                {
                    conoutf(CON_ERROR, "%s: OpenGL error 0x%X while publishing atlas page %u.", name(), uint(error), index);
                    publicationfailed = true;
                    wait("paused after an atlas publication error");
                    stop(PAUSED);
                    return;
                }
                if(denoiseiterations())
                {
                    if(filterdirty.empty()) filterdirty.resize(layout.triangles.size());
                    uint base = 0;
                    for(uint id : placement.charts)
                    {
                        const LightmapChart &chart = layout.charts[id];
                        const uint end = base + uint(chart.texels);
                        if(base < page.dirtyend && end > page.dirtyfirst) filterdirty[chart.surface] = 1;
                        base = end;
                        if(base >= page.dirtyend) break;
                    }
                    filterpending = true;
                }
                page.published = true;
                if(bakestate == COMPLETE && page.sparsedirty)
                {
                    glDeleteBuffers_(1, &page.sparsedirty);
                    page.sparsedirty = 0;
                    page.sparsepending = false;
                }
                page.dirtyfirst = ~0u;
                page.dirtyend = 0;
                if(!indirect() && skyintensity < 0) skyintensity = gibakeskyintensity();
                lastpublish = max(1, totalmillis);
                publication = ++publicationrevision;
            }
            invalidatelightmapraydebug();
        }

        void Bake::updateatlas()
        {
            if(dirty || sealed) return;
            // Publish accumulated changes and any ready filter results together.
            const bool preview = lightmapbakepreview && (fullbakeactive() || bakestate == RUNNING || bakestate == COMPLETE);
            const int lastupdate = max(max(lastpublish, lastfilter), preview ? lastpreviewupdate : 0);
            if(lastupdate && totalmillis - lastupdate < 1000) return;
            const uint64_t before = publication;
            publish(preview && bakestate == RUNNING);
            publishvisible();
            denoise();
            if(preview && publication != before) lastpreviewupdate = max(1, totalmillis);
            if(!fullbakeactive() && !previousdisplay.empty() && !retainedlightmapmapping().atlas.size && publicationready()) releasepreviousdisplay();
        }

        bool Bake::publicationready() const
        {
            if(dirty || bakestate != COMPLETE || swept || !lastpublish || publicationfailed) return false;
            const int iterations = denoiseiterations();
            if(!restored && !sealed && iterations && !filterfailed && (filterpending || filteriterations != iterations)) return false;
            const LightmapLayout &layout = lightmaplayout();
            if(pages.size() != layout.pages.size()) return false;
            for(uint i = 0; i < pages.size(); ++i) if(layout.pages[i].valid && !pages[i].published) return false;
            return true;
        }

        void Bake::denoise()
        {
            const int iterations = denoiseiterations();
            if(!iterations)
            {
                if(filteriterations)
                {
                    if(!sparse) publication = ++publicationrevision;
                    lastfilter = max(1, totalmillis);
                }
                filteriterations = 0;
                return;
            }
            if(filterfailed || !lastpublish || (!filterpending && iterations == filteriterations) || !preparefilterprogram()) return;

            const LightmapLayout &layout = lightmaplayout();
            const bool all = sparse || bakestate == COMPLETE || iterations != filteriterations;
            if(pages.size() != layout.pages.size()) return;
            if(!sparse) for(uint i = 0; i < pages.size(); ++i) if(layout.pages[i].valid && !pages[i].published) return;

            struct Range { uint first, end; };
            const auto append = [](std::vector<Range> &ranges, uint first, uint end)
            {
                if(first >= end) return;
                if(!ranges.empty() && ranges.back().end == first) ranges.back().end = end;
                else ranges.push_back({ first, end });
            };
            std::vector<std::vector<Range>> pageRanges(pages.size());
            std::vector<Range> spatialRanges;
            for(const LightmapChart &chart : layout.charts)
                if((!sparse || pages[chart.page].published) && (all || filterdirty[chart.surface]))
                    append(spatialRanges, uint(chart.firsttexel), uint(chart.firsttexel + chart.texels));
            for(uint i = 0; i < pages.size(); ++i)
            {
                if(sparse && !pages[i].published) continue;
                uint base = 0;
                for(uint id : placements[i].charts)
                {
                    const LightmapChart &chart = layout.charts[id];
                    const uint end = base + uint(chart.texels);
                    if(all || filterdirty[chart.surface]) append(pageRanges[i], base, end);
                    base = end;
                }
            }

            profiling::Scope timer(sparse ? profiling::LIGHTMAP_VISIBLE_FILTER : pass(profiling::SKYBAKE_ATLAS));
            const BatchBindings bindings;
            const BufferBinding guideBinding(2), inputBinding(3), placementBinding(4), outputBinding(5), changeBinding(6);
            if(!preparefiltergeometry(layout))
            {
                filterfailed = true;
                conoutf(CON_WARN, "%s: could not allocate lightmap filter storage.", name());
                return;
            }
            std::vector<ushort> zero;
            for(uint i = 0; i < pages.size(); ++i)
            {
                if(pageRanges[i].empty() || pages[i].filtered) continue;
                if(zero.empty()) zero.resize(size_t(layout.size)*layout.size*4);
                pages[i].filtered = createlightmaptexture(layout.size, GL_RGBA16F, GL_HALF_FLOAT, zero.data(), true);
                if(!pages[i].filtered)
                {
                    filterfailed = true;
                    conoutf(CON_WARN, "%s: could not allocate a filtered atlas page.", name());
                    return;
                }
            }

            glUseProgram_(filterprogram);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 2, filterguides);
            const size_t countbytes = layout.texels.size()*sizeof(uint);
            if(filterchanges)
            {
                const std::vector<uint> zeroChanges(layout.triangles.size(), 0);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, filterchanges);
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, countbytes, zeroChanges.size()*sizeof(uint), zeroChanges.data());
            }
            else
            {
                const std::vector<uint> zeroChanges(layout.texels.size() + layout.triangles.size(), 0);
                if(!upload(filterchanges, zeroChanges.size()*sizeof(uint), zeroChanges.data(), GL_DYNAMIC_COPY))
                {
                    filterfailed = true;
                    conoutf(CON_WARN, "%s: could not allocate lightmap filter change tracking.", name());
                    return;
                }
            }
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 6, filterchanges);
            glUniform1ui_(glGetUniformLocation_(filterprogram, "lightmapFilterTexels"), uint(layout.texels.size()));
            glUniform1i_(glGetUniformLocation_(filterprogram, "lightmapFilterAll"), all);
            glUniform1i_(glGetUniformLocation_(filterprogram, "lightmapFilterPartial"), sparse);
            const GLint location = glGetUniformLocation_(filterprogram, "lightmapFilterRange");
            const auto run = [&](uint first, uint end, int stride, int stage)
            {
                constexpr uint maxrecords = 65535*groupsize;
                while(first < end)
                {
                    const uint count = min(end - first, maxrecords);
                    glUniform4i_(location, first, count, stride, stage);
                    glDispatchCompute_((count + groupsize - 1)/groupsize, 1, 1);
                    first += count;
                }
            };

            // Read only the published raw atlas. Adaptive moments and the integration history never receive filter output.
            GLint previousStats;
            glActiveTexture_(GL_TEXTURE1);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousStats);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, filterscratch[1]);
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, filterscratch[0]);
            if(sparse)
            {
                run(0, uint(layout.texels.size()), 1, 4);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                // Neighbors on unvisited pages have zero samples on either side of the spatial filter.
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, filterscratch[1]);
                run(0, uint(layout.texels.size()), 1, 4);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, filterscratch[0]);
            }
            for(uint i = 0; i < pages.size(); ++i)
            {
                if(pageRanges[i].empty()) continue;
                glActiveTexture_(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, bakedtexture(signal, i));
                glActiveTexture_(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, pages[i].stats);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placements[i].pixels);
                for(const Range &range : pageRanges[i]) run(range.first, range.end, 1, 0);
            }
            glBindTexture(GL_TEXTURE_2D, GLuint(previousStats));
            glActiveTexture_(GL_TEXTURE0);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);

            int side = 0;
            for(int i = -1; i <= iterations; ++i)
            {
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, filterscratch[side]);
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 5, filterscratch[side ^ 1]);
                // Finish at unit stride so residuals from wide taps can diffuse between adjacent grid phases.
                const int stride = i < 0 || i == iterations ? 1 : 1 << i;
                for(const Range &range : spatialRanges) run(range.first, range.end, stride, i < 0 ? 1 : 2);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                side ^= 1;
            }

            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 3, filterscratch[side]);
            for(uint i = 0; i < pages.size(); ++i)
            {
                if(pageRanges[i].empty()) continue;
                if(sparse) glBindTexture(GL_TEXTURE_2D, bakedtexture(signal, i));
                glBindImageTexture_(0, pages[i].filtered, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
                const Placement &placement = placements[i];
                glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 4, placement.pixels);
                const uint valid = uint(layout.pages[i].valid);
                for(const Range &range : pageRanges[i])
                {
                    run(range.first, range.end, 1, 3);
                    run(valid + placement.paddingends[range.first], valid + placement.paddingends[range.end], 1, 3);
                }
            }
            glMemoryBarrier_(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            if(const GLenum error = glGetError())
            {
                filterfailed = true;
                conoutf(CON_WARN, "%s: OpenGL error 0x%X while filtering the atlas.", name(), uint(error));
                return;
            }
            filteriterations = iterations;
            filterpending = false;
            lastfilter = max(1, totalmillis);
            if(!sparse) publication = ++publicationrevision;
            std::fill(filterdirty.begin(), filterdirty.end(), 0);
        }

        void Bake::hudstatus(string &line, size_t valid) const
        {
            const char *label = indirect() ? "GI" : "Sky lighting";
            if(bakestate == COMPLETE)
            {
                formatstring(line, "%s  |  Baked", label);
                return;
            }
            const char *state = bakestate == RUNNING ? "Baking" : bakestate == PAUSED ? "Paused" : "Cancelled";
            if(!target || !valid)
            {
                formatstring(line, "%s  |  %s", label, state);
                return;
            }
            const double fraction = double(sweeptexels)/valid;
            if(confirmedpending == ~0u)
                formatstring(line, "%s  |  %s  |  Sweep %u: %.0f%% of texels queued", label, state, sweep + 1, 100*fraction);
            else if(adaptive)
                formatstring(line, "%s  |  %s  |  %u texels remaining  |  Sweep %u: %.0f%% queued",
                             label, state, confirmedpending, sweep + 1, 100*fraction);
            else
            {
                const double accepted = min(99.99, 100.0*confirmedsamples/(double(valid)*target));
                formatstring(line, "%s  |  %s  |  %.2f%% sampled  |  %u texels remaining", label, state, accepted, confirmedpending);
            }
        }
    }

    bool fullbakeactive()
    {
        return fullstage != FullBake::Idle;
    }

    float lightmapbakerotation()
    {
        return fullbakeactive() ? fullrotation : getskyboxrotation();
    }

    void fullbakelayout(int &size, int &padding, float &density)
    {
        if(!fullbakeactive()) return;
        size = fullsize;
        padding = fullpadding;
        density = fulldensity;
    }

    bool lightmapdisplaydirty()
    {
        return (sky.hasdisplay() && (sky.dirty || sky.previousdirty)) || (gi.hasdisplay() && (gi.dirty || gi.previousdirty));
    }

    int drawlightmapbakehud(int width, int height, float scale)
    {
        if(!editmode || !lightmapbakehud) return 0;
        string lines[8];
        int rows = 0;
        const size_t valid = lightmaplayout().texels.size();
        for(const Bake *job : { &sky, &gi })
        {
            const char *label = job->indirect() ? "GI" : "Sky lighting";
            const bool available = fullbakeactive() ? !job->previousdisplay.empty() : job->hasdisplay();
            const bool running = job->bakestate == RUNNING || job->bakestate == PAUSED;
            if(job->indirect() && fullstage == FullBake::Sky)
                formatstring(lines[rows++], "%s  |  Waiting%s", label, available ? " (using previous bake)" : "");
            else if(running)
            {
                job->hudstatus(lines[rows], valid);
                if(!job->previousdisplay.empty()) concatstring(lines[rows], " (using previous bake)");
                ++rows;
                if(*job->waiting) copystring(lines[rows++], job->waiting);
            }
            else if(fullbakeactive() && job->bakestate == COMPLETE)
                formatstring(lines[rows++], "%s  |  Baked (staged)%s", label, available ? " (using previous bake)" : "");
            else if(available && (job->dirty || job->previousdirty))
                formatstring(lines[rows++], "%s  |  Dirty (%s)", label,
                             !lightmapworldprobefallback() || hasremappedlightmapreceivers() ? "using previous bake" : "no matching world charts");
            else formatstring(lines[rows++], "%s  |  %s", label, available ? "Baked" : "Not baked");
        }
        const char *detail = probes::hudstatus(lines[rows], sizeof(lines[rows]),
                                              fullstage == FullBake::Sky || fullstage == FullBake::Lightmaps);
        ++rows;
        if(detail) copystring(lines[rows++], detail);
        if(fullstage == FullBake::Saving) copystring(lines[rows++], "Saving baked lighting...");
        else if(fullstatus && !fullbakeactive()) copystring(lines[rows++], fullstatus);
        float widest = 0;
        loopi(rows) widest = max(widest, text_widthf(lines[i]));
        const float step = FONTH*1.1f, panelheight = rows*step + FONTH/2.0f;
        const float units = min(scale, min(width/(widest + FONTH), height/(2*panelheight)));
        if(units <= 0) return 0;
        pushhudscale(units);
        resethudshader();
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        loopi(rows) draw_text(lines[i], width/units - text_widthf(lines[i]) - FONTH/2.0f, FONTH/2.0f + i*step);
        pophudmatrix();
        return int(ceilf(panelheight*units));
    }

    bool lightmapvisibilityactive()
    {
        const bool automatic = editmode && !fullbakeactive() && gibakeondemand && !(sky.dirty || gi.dirty || sky.previousdirty || gi.previousdirty) &&
                               (sky.wantsondemand() || gi.wantsondemand()) &&
                               !lightmapbakerunning(SKY_BAKE) && !lightmapbakerunning(INDIRECT_BAKE);
        return (automatic || lightmapvisibilitydebug) && !drawtex && glslversion >= 430 && hasCompute && hasSSBO &&
               glGetInteger64v_ && glGetInteger64i_v_ && glMemoryBarrier_;
    }

    bool lightmapautomaticdisplay()
    {
        return (gibakeondemand && lightmapvisibilityactive()) || sky.sparse || gi.sparse;
    }

    void resetlightmapvisibility(bool unload)
    {
        for(const VisiblePage &page : visiblepages) if(page.buffer) glDeleteBuffers_(1, &page.buffer);
        visiblepages.clear();
        visibilityframe = 0;
        visibilityphase = 0;
        if(!unload) return;
        if(visibilityresetticket) cancelcomputeprogram(visibilityresetticket);
        if(visibilityreset) glDeleteProgram_(visibilityreset);
        if(visibilityscheduleticket) cancelcomputeprogram(visibilityscheduleticket);
        if(visibilityschedule) glDeleteProgram_(visibilityschedule);
        visibilityscheduleticket = visibilityschedule = 0;
        visibilityschedulefailed = false;
        visibilityresetticket = visibilityreset = 0;
        visibilityresetfailed = false;
    }

    void beginlightmapvisibility()
    {
        if(!lightmapvisibilityactive())
        {
            if(!visiblepages.empty()) resetlightmapvisibility(false);
            return;
        }
        if(visibilityframe && ++visibilityphase < lightmapvisibilitystride*lightmapvisibilitystride) return;
        visibilityphase = 0;
        if(!++visibilityframe)
        {
            resetlightmapvisibility(false);
            visibilityframe = 1;
        }
    }

    bool bindlightmapvisibility(uint index, bool collect)
    {
        const LightmapLayout &layout = lightmaplayout();
        if(!visibilityframe || index >= layout.pages.size()) return false;
        if(visiblepages.empty()) visiblepages.resize(layout.pages.size());
        VisiblePage &page = visiblepages[index];
        if(!preparevisiblepage(page, index)) return false;
        if(collect && page.frame != visibilityframe &&
           !visibilityprogram(visibilityreset, visibilityresetticket, visibilityresetfailed, "Lightmap visibility reset", "lightmapvisibilityreset",
                              "sauerract/config/glsl/lighting/baking/visibility.cfg"))
            return false;
        GLint generic;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, 0, page.buffer);
        glBindBuffer_(GL_SHADER_STORAGE_BUFFER, generic);
        if(collect && page.frame != visibilityframe)
        {
            GLint program;
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram_(visibilityreset);
            glDispatchCompute_(1, 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glUseProgram_(program);
            page.frame = visibilityframe;
        }
        return true;
    }

    void setlightmapvisibilityparams(uint page, bool available)
    {
        const LightmapLayout &layout = lightmaplayout();
        LOCALPARAMI(bakeVisibility, available ? layout.size : 0, available ? int(layout.pages[page].valid) : 0, int(visibilityframe),
                    lightmapvisibilitystats);
        LOCALPARAMI(bakeVisibilitySampling, lightmapvisibilitystride, visibilityphase);
        LOCALPARAMI(bakeVisibilityView, lightmapvisibilitydebug, int(page), lightmapvisibilitysignal ? gibakesamples : skybakesamples,
                    lightmapvisibilitysignal ? gibakeadaptive : skybakeadaptive);
    }

    static void gibakeondemandstatus()
    {
        size_t requests = 0, commands = 0, padding = 0, dirty = 0, history = 0, atlases = 0;
        for(const VisiblePage &page : visiblepages) requests += page.bytes;
        for(const Placement &page : placements) if(page.gpupadding) padding += page.paddingends.size()*sizeof(uint);
        const LightmapLayout &layout = lightmaplayout();
        const size_t area = size_t(layout.size)*layout.size;
        size_t cpu = visiblepages.capacity()*sizeof(VisiblePage);
        const bool full = lightmapbakerunning(SKY_BAKE) || lightmapbakerunning(INDIRECT_BAKE);
        conoutf("On-demand lighting: %s, %d paths/frame, visibility stride %d, diagnostics %s",
                full ? "full bake" : !gibakeondemand ? "static" : lightmapscheduleonly ? "schedule only" : "automatic",
                gibakeondemandpaths, lightmapvisibilitystride, lightmapvisibilitystats ? "on" : "off");
        for(const Bake *job : { &sky, &gi })
        {
            const VisibleWork &visible = job->visible;
            const auto &s = visible.stats;
            if(visible.capacity) commands += (2*workheader + 12*size_t(visible.capacity))*sizeof(uint);
            cpu += visible.items.capacity()*sizeof(uint) + visible.iterations.capacity()*sizeof(VisibleWork::PageCursor);
            for(uint i = 0; i < job->pages.size(); ++i)
            {
                const Page &page = job->pages[i];
                if(page.history) history += layout.pages[i].valid*sizeof(Moments);
                if(page.sparsedirty) dirty += layout.pages[i].valid*sizeof(uint);
                atlases += area*(16*(page.stats != 0) + 8*(bakedtexture(job->signal, i) != 0) + 8*(page.filtered != 0));
            }
            if(job->restored) conoutf("%s: consuming a compatible display cache.", job->name());
            if(*job->waiting) conoutf("%s %s.", job->name(), job->waiting);
            if(!visible.capacity) continue;
            conoutf("%s page %u: %u visible, %u selected, %u deferred, %u accepted in the last reported batch, %.1f samples/s since start",
                    job->name(), visible.reportpage, s[10], s[19], s[15], s[20], 1000.0*visible.accepted/max(1, totalmillis - visible.started));
            if(lightmapvisibilitystats)
            {
                conoutf("  %u covered fragments, %u taps, %u duplicate taps, %u uninitialized, %u partial, %u converged, %u exhausted",
                        s[11], s[12], s[12] >= s[10] ? s[12] - s[10] : 0, s[29], s[30], s[13], s[14]);
                conoutf("  %.1f%% reused history, %u completed, %u paths, %u ClosestHit, %u AnyHit, %u rejected samples (%u attempts)",
                        s[10] ? 100.0*s[22]/s[10] : 0.0, s[21], s[25], s[23], s[24], s[26], s[27]);
                conoutf("  Totals: %llu accepted, %llu completed, %llu paths, %llu ClosestHit, %llu AnyHit, %llu attempts",
                        (unsigned long long)visible.accepted, (unsigned long long)visible.completed, (unsigned long long)visible.paths,
                        (unsigned long long)visible.closest, (unsigned long long)visible.any, (unsigned long long)visible.attempts);
            }
        }
        for(const Placement &page : placements) cpu += page.chartends.capacity()*sizeof(uint);
        conoutf("On-demand storage: %llu GPU bytes for visibility, %llu for work, buckets and staging, %llu for padding and dirty texels, %llu CPU bytes",
                (unsigned long long)requests, (unsigned long long)commands, (unsigned long long)(padding + dirty), (unsigned long long)cpu);
        conoutf("Shared baker storage: %llu GPU bytes of history, %llu of raw, statistics and filtered atlas textures",
                (unsigned long long)history, (unsigned long long)atlases);
    }
    COMMAND(gibakeondemandstatus, "");

    void marklightmapsdirty(bool skychanged)
    {
        cancelfullbake("the static scene changed");
        probes::layoutchanged();
        probes::markdirty();
        if(!previousdisplayprobes) previousdisplayprobes = lightmapprobesource();
        for(Bake *job : { &sky, &gi })
        {
            if(!skychanged && !job->indirect()) continue;
            // Keep the published solution. In-flight work must be restarted explicitly on the new scene.
            job->dirty |= job->hasdisplay() || job->bakestate == RUNNING || job->bakestate == PAUSED;
            if(!job->previousdisplay.empty()) job->previousdirty = true;
            if(job->bakestate == RUNNING || job->bakestate == PAUSED) job->stop(CANCELLED);
        }
    }

    void resetlightmapbakes(bool unload)
    {
        cancelfullbake(unload ? "map lighting unloaded" : "the lightmap layout changed");
        if(unload) fullstatus = nullptr;
        resetlightmapvisibility(unload);
        if(unload)
        {
            lastpreviewupdate = 0;
            *savedmap = *persistedpath = 0;
            savedmapcrc = 0;
            retainedsource = 0;
            for(Bake *job : { &sky, &gi }) clear(*job);
            clearretainedlightmapmapping();
            fencesync = nullptr;
            pollsync = nullptr;
            deletesync = nullptr;
        }
        else
        {
            const uint64_t displayprobes = lightmapdisplayprobesource();
            if(!retainedlightmapmapping().atlas.size && (sky.hasdisplay() || gi.hasdisplay()))
                retainlightmapmapping(capturelightmapmapping(lightmaplayout()), false);
            for(Bake *job : { &sky, &gi })
            {
                job->resetpages(true);
                job->haveenvironment = false;
                job->stop(IDLE);
            }
            previousdisplayprobes = displayprobes;
            if(retainedlightmapmapping().atlas.size && !retainedsource)
                retainedsource = displayprobes ? displayprobes : (++publicationrevision << 2);
        }
        releaseplacement();
    }

    bool lightmaplivepreview()
    {
        const auto published = [](const Bake &job)
        {
            return job.lastpublish && !job.publicationfailed && !job.dirty && !job.restored && !job.sealed;
        };
        const auto baking = [](const Bake &job) { return job.bakestate == RUNNING || job.bakestate == PAUSED; };
        return lightmapbakepreview && (fullbakeactive() || baking(sky) || baking(gi)) && (published(sky) || published(gi));
    }

    bool lightmapbakepreviewactive()
    {
        // Published atlases remain usable after the bake stops scheduling work.
        const auto available = [](const Bake &job)
        {
            return !job.previousdisplay.empty() || (!fullbakeactive() && job.lastpublish && !job.publicationfailed &&
                   (lightmapbakepreview || job.restored || job.bakestate == COMPLETE));
        };
        return lightmaplivepreview() || available(sky) || available(gi);
    }

    uint64_t lightmapprobesource()
    {
        if(compatibleprobes) return compatibleprobes;
        if(!sky.publicationready() || !gi.publicationready()) return 0;
        return (max(sky.publication, gi.publication) << 2) | (uint(gi.filterfailed) << 1) | uint(sky.filterfailed);
    }

    uint64_t lightmapdisplayprobesource()
    {
        return fullbakeactive() || previousdisplayprobes ? previousdisplayprobes : lightmapprobesource();
    }

    bool lightmapprobeinputsready()
    {
        return !sky.sparse && !gi.sparse && sky.visible.stage != VisibleWork::FINISHING && gi.visible.stage != VisibleWork::FINISHING;
    }

    bool lightmapbakewatching(BakeSignal signal)
    {
        const Bake &job = bake(signal);
        return (job.bakestate != IDLE && !job.sealed && !job.restored) || job.sparse || (editmode && gibakeondemand && !mainmenu);
    }

    bool lightmapbakerunning(BakeSignal signal)
    {
        return bake(signal).bakestate == RUNNING;
    }

    bool lightmapbakeautomatic(BakeSignal signal)
    {
        const Bake &job = bake(signal);
        return editmode && !fullbakeactive() && gibakeondemand && !mainmenu && !sky.dirty && !gi.dirty && !sky.previousdirty && !gi.previousdirty &&
               lightmapvisibilityactive() && !lightmapbakerunning(SKY_BAKE) && !lightmapbakerunning(INDIRECT_BAKE) && job.wantsondemand();
    }

    void lightmapbakewaiting(BakeSignal signal, const char *reason, bool failed)
    {
        bake(signal).wait(reason);
        if(failed && fullbakeactive()) bake(signal).stop(PAUSED);
    }

    GLuint bakedtexture(BakeSignal signal, uint page)
    {
        const auto &pages = bake(signal).pages;
        if(page >= pages.size() || (!pages[page].stats && !pages[page].published)) return 0;
        const LightmapPage &atlas = lightmaplayout().pages[page];
        return signal == INDIRECT_BAKE ? atlas.indirect : atlas.sky;
    }

    GLuint probebakedtexture(BakeSignal signal, uint page)
    {
        const Bake &job = bake(signal);
        if(!job.filterfailed && job.filteriterations > 0 && (job.sealed || job.filteriterations == job.denoiseiterations()) &&
           page < job.pages.size() && job.pages[page].filtered) return job.pages[page].filtered;
        return bakedtexture(signal, page);
    }

    float lightmapskydisplayintensity(bool preview)
    {
        const float intensity = preview || sky.previousdisplay.empty() ? sky.skyintensity : sky.previousskyintensity;
        return intensity >= 0 ? intensity : gibakeskyintensity();
    }

    GLuint Bake::displaytexture(uint page, bool raw) const
    {
        if(fullbakeactive() || !previousdisplay.empty() || retainedlightmapmapping().atlas.size)
        {
            if(page >= previousdisplay.size()) return 0;
            const auto &textures = previousdisplay[page];
            return !raw && textures[1] ? textures[1] : textures[0];
        }
        if(publicationfailed || page >= pages.size() || !pages[page].published) return 0;
        return raw ? bakedtexture(signal, page) : probebakedtexture(signal, page);
    }

    GLuint displaybakedtexture(BakeSignal signal, uint page, bool raw)
    {
        return bake(signal).displaytexture(page, raw || lightmapbakeraw);
    }

    GLuint previewbakedtexture(BakeSignal signal, uint page, bool raw)
    {
        const Bake &job = bake(signal);
        if(job.dirty || job.publicationfailed || page >= job.pages.size() || !job.pages[page].published) return 0;
        return raw || lightmapbakeraw ? bakedtexture(signal, page) : probebakedtexture(signal, page);
    }

    GLuint bakestatstexture(BakeSignal signal, uint page)
    {
        const auto &pages = bake(signal).pages;
        return page < pages.size() ? pages[page].stats : 0;
    }

    bool lightmapraydebugvalues(BakeSignal signal, uint page, int mode, std::vector<vec4> &values)
    {
        const auto &pages = bake(signal).pages;
        if(page >= pages.size() || !pages[page].history) return false;
        std::vector<Moments> history(lightmaplayout().pages[page].valid);
        GLint previous;
        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &previous);
        glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
        glBindBuffer_(GL_COPY_READ_BUFFER, pages[page].history);
        glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, history.size()*sizeof(Moments), history.data());
        glBindBuffer_(GL_COPY_READ_BUFFER, previous);
        values.reserve(history.size());
        for(const Moments &texel : history)
        {
            if(mode == 19)
            {
                const float attempts = float(texel.paths[3]);
                values.emplace_back(sqrtf(float(texel.work[1])/max(attempts, 1.0f)), 0, 0, float(attempts > 0));
                continue;
            }
            const vec4 &metrics = texel.raymetrics;
            if(mode <= 18)
            {
                const uint events[] = { texel.rayevents[3], texel.rayevents[2], texel.rayevents[1], texel.rayevents[0] };
                values.emplace_back(sqrtf(float(events[mode - 15])/max(metrics.w, 1.0f)), 0, 0, float(metrics.w > 0));
            }
            else if(mode == 20)
            {
                const float distance = clamp(log2f(1 + metrics.x/max(metrics.y, 1.0f))/12.0f, 0.0f, 1.0f);
                values.emplace_back(distance, distance, metrics.y > 0 ? distance : 0.25f, float(metrics.w > 0));
            }
            else
            {
                const float displacement = clamp(log2f(1 + 1024*metrics.z)/8.0f, 0.0f, 1.0f);
                values.emplace_back(displacement, displacement, displacement, float(metrics.w > 0));
            }
        }
        return true;
    }

    void lightmapbakebatch(BakeSignal signal, Shader &trace, bool sparse)
    {
        if(sparse) bake(signal).sparsebatch(trace);
        else bake(signal).batch(trace);
    }

    bool lightmapsidecarpath(string &filename, const char *extension)
    {
        string map;
        copystring(map, *savedmap ? savedmap : game::getclientmap());
        fixmapname(map);
        if(!*map || map[0] == '/' || map[0] == '\\') return false;
        formatstring(filename, "sauerract/maps/%s.%s", map, extension);
        path(filename);
        return true;
    }

    uint lightmapsidecarcrc()
    {
        return savedmapcrc ? savedmapcrc : getmapcrc();
    }

    void lightmapmapwritten(const char *name, uint crc)
    {
        if(!crc || !name || !*name) return;
        string map;
        copystring(map, name);
        fixmapname(map);
        if(!*map || map[0] == '/' || map[0] == '\\') return;
        copystring(savedmap, map);
        const bool changed = crc != lightmapsidecarcrc();
        savedmapcrc = crc;
        if(pairedoutput.file) pairedoutput.close(true);
        string destination;
        if(changed || !lightmapsidecarpath(destination, pairedextensions[0]) || strcmp(destination, persistedpath))
            persistedsource = 0;
        failedsource = 0;
        probes::resavesidecar();
    }

    bool hassavedlightmaps()
    {
        string name;
        if(!bakedlightmapsupported() || !lightmapsidecarcrc()) return false;
        for(const char *extension : pairedextensions)
            if(lightmapsidecarpath(name, extension) && fileexists(findfile(name, "rb"), "rb")) return true;
        return false;
    }

    uint64_t lightmapcachekey()
    {
        return persistedsource && persistedsource == lightmapdisplayprobesource() ? persistedkey : 0;
    }

    void refreshpairedprobeoutput()
    {
        if(!persistedsource || !lightmapcachekey() || fullbakeactive()) return;
        if(pairedoutput.file) pairedoutput.close(true);
        persistedsource = failedsource = 0;
    }

    static bool loadsavedlightmaps(const char *name)
    {
        std::unique_ptr<stream> file(openfile(name, "rb"));
        if(!file) return false;
        char magic[4];
        if(file->read(magic, sizeof(magic)) != sizeof(magic) || memcmp(magic, "SAGI", 4)) return false;
        const uint version = file->getlil<uint>(), crc = file->getlil<uint>();
        if((version != 1 && version != sidecarversion && version != probessidecarversion) || !crc) return false;
        const uint64_t low = file->getlil<uint>(), high = file->getlil<uint>();
        const uint size = file->getlil<uint>(), pages = file->getlil<uint>();
        const float density = file->getlil<float>();
        const uint padding = file->getlil<uint>();
        if(size < 64 || size > uint(hwtexsize) || size > 2048 || !pages || !std::isfinite(density) ||
           density < 1 || density > 256 || !padding || padding > 16) return false;
        const uint64_t pagebytes = uint64_t(size)*size*8, payload = 2ull*pages*pagebytes;
        if(payload > 512ull*1024*1024) return false;
        const stream::offset filesize = file->size(), payloadstart = file->tell();
        stream::offset mappingbytes = filesize - stream::offset(sidecarheadersize + payload + sidecarfootersize);
        uint probebytes = 0;
        if(version == probessidecarversion)
        {
            if(mappingbytes <= 4 || !file->seek(-4, SEEK_END)) return false;
            probebytes = file->getlil<uint>();
            if(!probebytes || mappingbytes <= stream::offset(probebytes) + 4 || !file->seek(payloadstart)) return false;
            mappingbytes -= stream::offset(probebytes) + 4;
        }
        const uint64_t savedlayoutkey = low | (high << 32);
        if(version == 1 && (mappingbytes || !savedlayoutkey)) return false;
        uint dirty = 0;
        float intensity = getvar("lightingsky") ? getfvar("lightingskyintensity") : 0.0f;
        LightmapMapping mapping;
        if(version != 1)
        {
            mapping.atlas.size = int(size);
            mapping.atlas.padding = int(padding);
            mapping.atlas.density = density;
            mapping.atlas.pages.resize(pages);
            if(!readmapping(*file, mappingbytes, mapping, version, dirty, intensity)) return false;
        }
        LightmapLayout original;
        bool compatible = false;
        if(savedlayoutkey)
        {
            // Version 1 has no receiver table. Only use the reconstructed mapping if the full saved key agrees.
            original = buildlightmaplayout(int(size), int(padding), density);
            compatible = original.pages.size() == pages && cachelayoutkey(original) == savedlayoutkey &&
                         (version == 1 || matcheslightmapmapping(original, mapping));
            if(compatible) rasterlightmaps(original);
        }
        if(version == 1 && !compatible) return false;
        if(crc != lightmapsidecarcrc()) dirty = 3;
        const bool detached = !compatible;
        const LightmapLayout &atlas = detached ? mapping.atlas : original;

        std::vector<ushort> pixels(size_t(pagebytes/sizeof(ushort)));
        std::vector<GLuint> textures(size_t(2*pages), 0);
        uint64_t hash = hashseed;
        bool ok = true;
        for(size_t i = 0; i < textures.size(); ++i)
        {
            if(file->read(pixels.data(), size_t(pagebytes)) != pagebytes)
            {
                ok = false;
                break;
            }
            hash = hashbytes(hash, pixels.data(), size_t(pagebytes));
            if(!atlas.pages[i % pages].valid) continue;
            lilswap(pixels.data(), pixels.size());
            textures[i] = createlightmaptexture(atlas.size, GL_RGBA16F, GL_HALF_FLOAT, pixels.data(), true);
            if(!textures[i])
            {
                ok = false;
                break;
            }
        }
        const uint64_t hashlo = file->getlil<uint>(), hashhi = file->getlil<uint>();
        if(!ok || !hash || hash != (hashlo | (hashhi << 32)))
        {
            glDeleteTextures(GLsizei(textures.size()), textures.data());
            return false;
        }
        for(Bake *job : { &sky, &gi }) clear(*job);
        clearretainedlightmapmapping();
        if(detached) retainlightmapmapping(std::move(mapping));
        else adoptlightmaplayout(std::move(original));
        const uint64_t source = (++publicationrevision << 2);
        const bool sameworld = !detached || crc == lightmapsidecarcrc() || hasremappedlightmapreceivers();
        previousdisplayprobes = (dirty || detached) && sameworld ? source : 0;
        retainedsource = detached ? source : 0;
        for(Bake *job : { &sky, &gi })
        {
            job->dirty = (dirty & (job->indirect() ? 2u : 1u)) != 0;
            job->publication = publicationrevision;
            if(detached)
            {
                job->previousdirty = job->dirty;
                job->previousskyintensity = intensity;
                job->previousdisplay.resize(pages);
                for(uint i = 0; i < pages; ++i) job->previousdisplay[i][0] = textures[i + (job->indirect() ? pages : 0)];
                continue;
            }
            job->pages.resize(pages);
            for(uint i = 0; i < pages; ++i)
            {
                GLuint &dest = lightmapbaketexture(job->signal, i);
                if(dest) glDeleteTextures(1, &dest);
                dest = textures[i + (job->indirect() ? pages : 0)];
                job->pages[i].published = dest != 0;
            }
            job->restored = true;
            job->skyintensity = intensity;
            job->lastpublish = max(1, totalmillis);
            job->stop(COMPLETE);
        }
        persistedsource = source;
        persistedkey = hash;
        copystring(persistedpath, name);
        conoutf(dirty ? "Loaded baked sky and GI lightmaps as dirty." : "Loaded baked sky and GI lightmaps from the map sidecar.");
        if(probebytes) probes::loadembeddedbake(*file, probebytes);
        return true;
    }

    bool loadsavedlightmaps()
    {
        string name;
        for(const char *extension : pairedextensions)
            if(lightmapsidecarpath(name, extension) && loadsavedlightmaps(name)) return true;
        return false;
    }

    static bool commitexport(Export &output, bool success)
    {
        if(success)
        {
            success = output.file->flush();
            output.file.reset();
            if(success)
            {
#ifdef WIN32
                success = MoveFileExA(output.source, output.destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
                success = rename(output.source, output.destination) == 0;
#endif
            }
        }
        output.close(!success);
        return success;
    }

    static bool finishpairedexport(Export &exportfile)
    {
        const uint64_t hash = exportfile.key;
        if(!exportfile.file->putlil(uint(hash)) || !exportfile.file->putlil(uint(hash >> 32))) return false;
        if(!exportfile.embedprobes) return true;
        const uint bytes = probes::writebake(*exportfile.file, exportfile.sourceversion, hash);
        return bytes && exportfile.file->putlil(bytes);
    }

    namespace
    {
        uint64_t fullbakeconfiguration()
        {
            uint64_t key = hashseed;
            for(const char *name : { "skybakesamples", "skybakeadaptive", "skybakedenoise", "skylightingspatialiterations",
                                     "gibakesamples", "gibakebounces", "gibakeadaptive", "gibakeadaptiveminsamples", "gibakeadaptiveresample",
                                     "gibakerussianroulette", "gibakeenvironmentimportance", "gibakeemissiveimportance",
                                     "gibakedenoise", "gispatialiterations", "gienvimportance", "lightingsky", "lightingskydistributionres",
                                     "lightingskymask", "lightingskyvisibility", "lightingskyimportance",
                                     "giprobesspacing", "giprobesamples", "giprobebakemode" })
            {
                const int value = getvar(name);
                key = hashbytes(key, &value, sizeof(value));
            }
            const float values[] = { gibakeadaptiveabsolute, gibakeadaptivethreshold, getfvar("lightingskyintensity"),
                                     renderer::pbrroughnessscale, renderer::pbrspecularscale };
            return hashbytes(key, values, sizeof(values));
        }

        const char *fullbakestagename()
        {
            switch(fullstage)
            {
                case FullBake::Sky: return "sky lighting";
                case FullBake::Lightmaps: return "GI lightmaps";
                case FullBake::Probes: return "lighting probes";
                case FullBake::Saving: return "save";
                default: return "preparation";
            }
        }

        void startfullbake()
        {
            if(fullbakeactive() || probes::bakerunning() || sky.bakestate == RUNNING || gi.bakestate == RUNNING ||
               sky.bakestate == PAUSED || gi.bakestate == PAUSED)
            {
                conoutf("A lighting bake is already in progress. Resume or cancel it first.");
                return;
            }
            fullstatus = nullptr;
            if(!lightmapsidecarcrc())
            {
                fullstatus = "Bake needs a saved map";
                conoutf(CON_ERROR, "[bakegi] Save the map before baking.");
                return;
            }
            if(glslversion < 430 || !hasCompute || hwtexsize < 64 || maxdrawbufs < 5 || !bakedlightmapsupported() ||
               !glGetBufferSubData_ || !raytracing::supported() || !bakelightstoragesupported())
            {
                fullstatus = "GPU baking unavailable";
                conoutf(CON_ERROR, "[bakegi] GPU, shader storage or G-buffer support required by the bakers is unavailable.");
                return;
            }
            if(mainmenu || !worldroot || !*game::getclientmap())
            {
                fullstatus = "Bake needs a named map";
                conoutf(CON_ERROR, "[bakegi] Load a named map before baking.");
                return;
            }
            loadqueuedmaplighting();
            if(!preparestart()) return;

            fullconfig = fullbakeconfiguration();
            fullsize = min(getvar("lightmapatlassize"), hwtexsize);
            fullpadding = max(1, getvar("lightmappadding"));
            fulldensity = getfvar("lightmapdensity");
            fullrotation = getskyboxrotation();
            fullmapcrc = lightmapsidecarcrc();
            fulllayoutrevision = 0;
            fullsceneready = false;
            previousdisplayprobes = lightmapdisplayprobesource();
            fullstage = FullBake::Sky;
            for(Bake *job : { &sky, &gi })
            {
                job->resetpages(true);
                job->dirty = job->haveenvironment = false;
                job->waiting = "";
                job->stop(IDLE);
            }
            conoutf("[bakegi] Preparing scene and baking sky lighting.");
            sky.start();
        }

        void cancelfullbake(const char *reason, bool failed)
        {
            if(!fullbakeactive()) return;
            conoutf(failed ? CON_ERROR : CON_WARN, "[bakegi] %s during %s: %s.", failed ? "Failed" : "Cancelled", fullbakestagename(), reason);
            if(fullstage == FullBake::Probes || fullstage == FullBake::Saving) probes::cancelbake();
            pairedoutput.close(true);
            for(Bake *job : { &sky, &gi })
            {
                job->resetpages(true, false);
                job->dirty = job->haveenvironment = false;
                job->waiting = "";
                job->stop(IDLE);
            }
            releaseplacement();
            releasescratch();
            fullstage = FullBake::Idle;
            fullstatus = failed ? "Bake failed" : "Bake cancelled";
            raytracing::require(raytracing::SKY_BAKE, false);
        }

        bool checkfullbake()
        {
            if(!fullbakeactive()) return true;
            if(lightmapsidecarcrc() != fullmapcrc || (fulllayoutrevision && fulllayoutrevision != lightmaplayout().revision))
            {
                cancelfullbake("the map or its lightmap layout changed");
                return false;
            }
            if(fullbakeconfiguration() != fullconfig)
            {
                cancelfullbake("a transport, filtering or probe bake setting changed");
                return false;
            }
            if(!fulllayoutrevision) fulllayoutrevision = lightmaplayout().revision;
            return true;
        }

        bool confirmfullbakescene()
        {
            if(!fullbakeactive()) return true;
            const uint geometry = raytracing::staticgeneration(), skyrevision = skysourcerevision(), atmosphere = skyatmosphererevision();
            const uint64_t materials = raytracing::staticmaterialsignature(false);
            if(fullsceneready && (geometry != fullgeometry || skyrevision != fullskyrevision || atmosphere != fullatmosphererevision ||
                                 materials != fullmaterialsignature))
            {
                cancelfullbake("the traced scene, sky or materials changed");
                return false;
            }
            fullsceneready = true;
            fullgeometry = geometry;
            fullskyrevision = skyrevision;
            fullatmosphererevision = atmosphere;
            fullmaterialsignature = materials;
            return true;
        }

        void advancefullbake()
        {
            if(!fullbakeactive()) return;
            if(fullstage == FullBake::Sky || fullstage == FullBake::Lightmaps)
            {
                Bake &job = fullstage == FullBake::Sky ? sky : gi;
                if(job.bakestate == CANCELLED)
                {
                    cancelfullbake(*job.waiting ? job.waiting : "cancelled by the editor", *job.waiting != 0);
                    return;
                }
                if((job.bakestate == PAUSED && *job.waiting) || job.publicationfailed || job.filterfailed ||
                   (filtershaderfailed && job.denoiseiterations()))
                {
                    cancelfullbake(*job.waiting ? job.waiting : "could not publish the lightmap atlas", true);
                    return;
                }
                if(!job.publicationready()) return;
                if(fullstage == FullBake::Sky)
                {
                    fullstage = FullBake::Lightmaps;
                    conoutf("[bakegi] Sky lighting complete. Baking GI lightmaps.");
                    gi.start();
                }
                else
                {
                    fullstage = FullBake::Probes;
                    conoutf("[bakegi] GI lightmaps complete. Baking lighting probes.");
                    probes::startbake(true);
                }
                return;
            }
            if(const char *error = probes::bakeerror())
            {
                cancelfullbake(error, strcmp(error, "cancelled") != 0);
                return;
            }
            if(fullstage == FullBake::Probes)
            {
                if(!probes::bakeready()) return;
                fullstage = FullBake::Saving;
                conoutf("[bakegi] Lighting probes complete. Saving baked lighting.");
            }

            const LightmapLayout &layout = lightmaplayout();
            const uint64_t source = lightmapprobesource(), bytes = uint64_t(layout.size)*layout.size*layout.pages.size()*16;
            bool success = source && bytes && bytes <= 512ull*1024*1024 &&
                           (pairedoutput.file || beginsave(pairedoutput, layout, source));
            const size_t pages = 2*layout.pages.size();
            if(success && pairedoutput.page < pages) success = savepage(pairedoutput, layout);
            if(success && pairedoutput.page < pages) return;
            const uint64_t hash = pairedoutput.key;
            if(!commitexport(pairedoutput, success && pairedoutput.embedprobes && finishpairedexport(pairedoutput)))
            {
                cancelfullbake("could not write the paired lighting file", true);
                return;
            }

            sky.releasepreviousdisplay();
            gi.releasepreviousdisplay();
            sky.sealed = gi.sealed = true;
            clearretainedlightmapmapping();
            retainedsource = previousdisplayprobes = 0;
            persistedsource = compatibleprobes = source;
            persistedkey = hash;
            failedsource = 0;
            copystring(persistedpath, pairedoutput.path);
            written = true;
            fullstage = FullBake::Idle;
            probes::publishbake();
            raytracing::require(raytracing::SKY_BAKE, false);
            conoutf("[bakegi] Bake complete. Saved and activated baked lighting.");
        }
    }

    void pairedbakeoutput()
    {
        if(fullbakeactive() || sky.sparse || gi.sparse) return;
        const LightmapMapping &mapping = retainedlightmapmapping();
        const bool retained = mapping.atlas.size != 0;
        const bool replacing = !retained && (!sky.previousdisplay.empty() || !gi.previousdisplay.empty());
        const uint64_t source = retained ? retainedsource : replacing ? 0 : lightmapdisplayprobesource();
        if(pairedoutput.file && (pairedoutput.sourceversion != source || pairedoutput.retained != retained)) pairedoutput.close(true);
        if(!lightmapsidecarcrc() || !source || source == persistedsource || source == failedsource) return;
        const LightmapLayout &layout = retained ? mapping.atlas : lightmaplayout();
        const uint64_t bytes = uint64_t(layout.size)*layout.size*layout.pages.size()*16;
        bool success = bytes && bytes <= 512ull*1024*1024 && (pairedoutput.file || beginsave(pairedoutput, layout, source, retained));
        const size_t pages = 2*layout.pages.size();
        if(success && pairedoutput.page < pages) success = savepage(pairedoutput, layout);
        if(success && pairedoutput.page < pages) return;
        const uint64_t hash = pairedoutput.key;
        if(commitexport(pairedoutput, success && finishpairedexport(pairedoutput)))
        {
            persistedsource = source;
            persistedkey = hash;
            copystring(persistedpath, pairedoutput.path);
            conoutf("Saved baked sky and GI lightmaps to %s.", pairedoutput.path);
        }
        else
        {
            failedsource = source;
            conoutf(CON_ERROR, "Could not save paired sky and GI lightmaps. Use savelightmaps to retry.");
        }
    }

    ICOMMAND(savelightmaps, "", (),
    {
        if(fullbakeactive()) conoutf("The complete bake will be saved when its probes are ready.");
        else if(!lightmapsidecarcrc()) conoutf("Save the map before writing its lighting sidecars.");
        else if(sky.sparse || gi.sparse) conoutf("Complete full Sky Lighting and GI bakes before saving the on-demand results.");
        else if(!lightmapdisplayprobesource() && !retainedsource) conoutf("Finish the sky and GI lightmap bakes before saving.");
        else
        {
            string destination;
            if(lightmapsidecarpath(destination, pairedextensions[0]) && strcmp(destination, persistedpath)) persistedsource = 0;
            failedsource = 0;
            pairedbakeoutput();
        }
    });

    static void skybakeoutput()
    {
        if(sky.bakestate != COMPLETE || sky.dirty || sky.swept || sky.publicationfailed || sky.sparse || written || failedsave) return;
        const LightmapLayout &layout = lightmaplayout();
        bool success = output.file || beginsave(output, layout, 0);
        if(success && output.page < layout.pages.size()) success = savepage(output, layout);
        if(success && output.page < layout.pages.size()) return;
        success = commitexport(output, success);
        written = success;
        failedsave = !success;
        if(success) conoutf("Saved Sky Lighting atlas to %s.", output.path);
        else conoutf(CON_ERROR, "Could not save Sky Lighting atlas to %s. Use saveskybake to retry.", output.path);
    }

    void renderlightmapbakes(bool lightsready)
    {
        if(drawtex || !checkfullbake()) return;
        beginlightmapvisibility();
        const bool running = lightmapbakerunning(SKY_BAKE) || lightmapbakerunning(INDIRECT_BAKE);
        const bool automatic = glDispatchComputeIndirect_ && glDrawArraysIndirect_ &&
                               (lightmapbakeautomatic(SKY_BAKE) || lightmapbakeautomatic(INDIRECT_BAKE));
        raytracing::require(raytracing::SKY_BAKE, fullbakeactive() || running || automatic);
        for(Bake *job : { &sky, &gi })
        {
            if(job->visible.stage == VisibleWork::FINISHING) job->pollvisible();
            if(!automatic && job->visible.stage != VisibleWork::FINISHING && job->visible.gpu) job->visible.release();
        }
        const bool watchsky = lightmapbakewatching(SKY_BAKE), indirect = lightmapbakewatching(INDIRECT_BAKE);
        const bool tracing = running || automatic;
        if(!tracing) ::renderer::lighting::gi::releaselightmapbakeproposals();
        if(!watchsky && !indirect) return;

        if(fullbakeactive() && raytracing::sceneuploadfailed())
        {
            cancelfullbake("could not upload the traced scene", true);
            return;
        }
        const char *reason = nullptr;
        if(tracing && (glslversion < 430 || !hasCompute || !glGetBufferSubData_ || !glGetInteger64v_ || !glBindSampler_))
            reason = "requires OpenGL 4.3 GPU baking support";
        else if(tracing && !lightsready)
        {
            if(fullbakeactive())
            {
                cancelfullbake("could not prepare bake light storage", true);
                return;
            }
            reason = "waits for bake light storage";
        }
        else if((tracing || fullbakeactive()) && (!raytracing::prepare() || raytracing::scenepending())) reason = "waits for the traced scene";
        else if((tracing || fullbakeactive()) && !raytracing::preparereflectionmaterials())
        {
            if(fullbakeactive())
            {
                cancelfullbake("could not prepare traced materials", true);
                return;
            }
            reason = "waits for the traced materials";
        }
        if(reason)
        {
            if(watchsky) lightmapbakewaiting(SKY_BAKE, reason);
            if(indirect) lightmapbakewaiting(INDIRECT_BAKE, reason);
            return;
        }
        if(!confirmfullbakescene()) return;
        const LightStorage storage = lightstorage();
        BakeEnvironment key;
        key.geometry = raytracing::staticgeneration();
        key.sky = skysourcerevision();
        key.atmosphere = skyatmosphererevision();
        key.rotation = bakeskyactive() ? lightmapbakerotation() : 0;
        if(key.atmosphere) key.sun = getdirectionallightdir();
        const bool autosky = automatic && lightmapbakeautomatic(SKY_BAKE);
        const bool autogi = automatic && lightmapbakeautomatic(INDIRECT_BAKE);
        const int skypaths = !autosky ? 0 : autogi ? (gibakeondemandpaths + (visibilityframe & 1u))/2 : gibakeondemandpaths;
        if(watchsky && !bake(SKY_BAKE).restored)
        {
            Bake &job = bake(SKY_BAKE);
            bool trace = false;
            if(job.bakestate == RUNNING || autosky)
            {
                key.materials = raytracing::staticmaterialsignature(true);
                trace = job.environment(key, autosky);
            }
            job.updateatlas();
            if(trace)
            {
                if(job.bakestate == RUNNING) ::renderer::lighting::gi::renderlightmapbaketrace(SKY_BAKE, key, storage);
                else if(job.selectvisible(skypaths)) ::renderer::lighting::gi::renderlightmapbaketrace(SKY_BAKE, key, storage, true);
            }
            if(!fullbakeactive()) skybakeoutput();
        }
        if(indirect && !bake(INDIRECT_BAKE).restored)
        {
            Bake &job = bake(INDIRECT_BAKE);
            bool trace = false;
            if(job.bakestate == RUNNING || autogi)
            {
                key.materials = raytracing::staticmaterialsignature(false);
                uint dynamics;
                lightstoragerevisions(key.lights, dynamics);
                key.bounces = gibakebounces;
                key.roughness = pbrroughnessscale;
                key.specular = pbrspecularscale;
                key.intensity = gibakeskyintensity();
                trace = job.environment(key, autogi);
            }
            job.updateatlas();
            if(trace)
            {
                if(job.bakestate == RUNNING) ::renderer::lighting::gi::renderlightmapbaketrace(INDIRECT_BAKE, key, storage);
                else if(job.selectvisible(gibakeondemandpaths - skypaths))
                    ::renderer::lighting::gi::renderlightmapbaketrace(INDIRECT_BAKE, key, storage, true);
            }
        }
        // A screen-space atlas signal uses a single chart mapping for both components.
        if(!fullbakeactive() && retainedlightmapmapping().atlas.size && (sky.previousdisplay.empty() || sky.publicationready()) &&
           (gi.previousdisplay.empty() || gi.publicationready()))
        {
            sky.releasepreviousdisplay();
            gi.releasepreviousdisplay();
            clearretainedlightmapmapping();
            retainedsource = 0;
        }
        advancefullbake();
    }
}

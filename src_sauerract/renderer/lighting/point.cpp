#include "../../engine/engine.h"
#include "../profiler.h"
#include "lighting.h"

#include <vector>

namespace renderer
{
    namespace lighting
    {
        VARFP(lightingpoint, 0, 1, 1, invalidatelightinghistory(TEMPORAL_DIRECT));
        FVARFP(lightingpointemissionradius, 0, 0, 4096, maplightschanged());
        VAR(lightingpointdebug, 0, 0, 9);
        extern int lightingsamples;

        bool mappoint(const extentity &light)
        {
            return light.type == ET_LIGHT && (!light.attached || light.attached->type != ET_SPOTLIGHT) &&
                   (light.emitter.type == LIGHT_POINT || light.emitter.type == LIGHT_SPHERE);
        }

        float pointemissionradius(const extentity &light)
        {
            const float radius = light.emitter.type == LIGHT_SPHERE ? light.emitter.radius : lightingpointemissionradius;
            return radius > 0 ? max(radius, 1e-6f) : 0;
        }

        namespace
        {
            GLuint gridbuffer;
            size_t gridcapacity, packedslotwords;
            int packedside, previouspackedtiles;
            std::vector<LocalLightBounds> bounds;
            std::vector<int> grid, cursors;
            GLuint depthprograms[2][4];
            bool depthattempted[2][4];
            int refinedbase, gridtiles;
            size_t recordwords;

            GLuint localdepthprogram(bool multisample)
            {
                if(gdepthformat < 0 || gdepthformat >= 4) return 0;
                GLuint &program = depthprograms[multisample][gdepthformat];
                bool &attempted = depthattempted[multisample][gdepthformat];
                if(attempted) return program;
                attempted = true;
                defformatstring(command, "exec sauerract/config/glsl/lighting/localdepth.cfg; physicallocaldepthsource %d", int(multisample));
                char *source = executestr(command);
                if(source && *source)
                {
                    const char *sources[] = { "#version 430\n", source };
                    program = compilecomputeprogram("Physical local light depth refinement", sources, 2);
                }
                delete[] source;
                return program;
            }

            int directdemand(uint32_t flags)
            {
                return (flags & DELTA ? DIRECT_DELTA : DIRECT_DIFFUSE) | (flags & SPECULAR ? DIRECT_SPECULAR : 0);
            }

            void appendbounds(const GPULight *lights, int count, int first, LightStorage &storage)
            {
                loopi(count)
                {
                    const GPULight &light = lights[i];
                    const uint32_t flags = light.metadata[2];
                    const uint32_t type = light.metadata[1];
                    if(!(flags & (ENABLED | UNBOUNDED)) || (flags & SECONDARY) || type == SUN || type == SKY) continue;
                    const bool point = (flags & POINT_RT) != 0;
                    const bool spot = (flags & SPOT_RT) != 0;
                    const bool area = (flags & AREA_RT) != 0;
                    if((point && !lightingpoint) || (spot && !lightingspot) || (area && !point && !lightingarea)) continue;
                    const bool emitterbounds = (point && lightingpointdebug == 2) || (spot && lightingspotdebug == 2);
                    float radius = emitterbounds ? max(light.shapeInner[0], light.positionRange[3]) : light.positionRange[3];
                    if(area && lightingareadebug == 2)
                        radius = max(radius, point ? light.shapeInner[0] : light.directionOuter[3]);
                    float sx1 = -1, sy1 = -1, sx2 = 1, sy2 = 1, sz1, sz2;
                    if(!(flags & UNBOUNDED))
                    {
                        if(radius <= 0) continue;
                        vec center(light.positionRange);
                        if(spot && lightingspotdebug != 1 && lightingspotdebug != 2) tightenspotbounds(light, center, radius);
                        if(!calcspherescissor(center, radius, sx1, sy1, sx2, sy2, sz1, sz2)) continue;
                    }

                    // Allow for projection rounding at the bounds and for samples near a pixel edge.
                    const int x1 = max(0, int(floorf((sx1*0.5f + 0.5f)*vieww)) - 1);
                    const int y1 = max(0, int(floorf((sy1*0.5f + 0.5f)*viewh)) - 1);
                    const int x2 = min(vieww - 1, int(ceilf((sx2*0.5f + 0.5f)*vieww)));
                    const int y2 = min(viewh - 1, int(ceilf((sy2*0.5f + 0.5f)*viewh)));
                    if(x1 > x2 || y1 > y2) continue;
                    bounds.push_back({ x1/LOCAL_LIGHT_TILE_SIZE, y1/LOCAL_LIGHT_TILE_SIZE, x2/LOCAL_LIGHT_TILE_SIZE,
                                       y2/LOCAL_LIGHT_TILE_SIZE, first + i, flags });
                    storage.directdemand |= directdemand(flags);
                    storage.pointactive |= point && !(area && lightingarea);
                    storage.spotactive |= spot;
                    storage.areaactive |= area && lightingarea;
                }
            }

            // A reduced cell uses the tile of its representative native receiver. Reserve only the samples that
            // native shading may need. Checkerboard keeps delta diffuse in the diffuse signal.
            size_t appendsampletiles(int tileswide, int tileshigh, int width, int height, int sunrecords, bool checkerboard)
            {
                const int cells = tileswide*tileshigh;
                const size_t headers = grid.size();
                if(size_t(cells) > (gridcapacity - headers)/5) return 0;
                cursors.assign(cells, sunrecords);
                for(const LocalLightBounds &rect : bounds)
                {
                    if(!(rect.flags & SPECULAR) && (checkerboard || !(rect.flags & DELTA))) continue;
                    const int records = rect.flags & DELTA ? 1 : lightingsamples;
                    for(int y = rect.y1; y <= rect.y2; ++y)
                        for(int x = rect.x1; x <= rect.x2; ++x)
                        {
                            int &count = cursors[y*tileswide + x];
                            if(count > int(gridcapacity/7) - records) return 0;
                            count += records;
                        }
                }
                grid.resize(headers + 5*cells);
                size_t words = grid.size();
                for(int tile = 0; tile < cells; ++tile)
                {
                    const int x = tile%tileswide, y = tile/tileswide;
                    // Bound the texel-center mapping conservatively at rounded tile boundaries.
                    int left = max(0, int(int64_t(x*LOCAL_LIGHT_TILE_SIZE)*width/vieww) - 1);
                    const int top = max(0, int(int64_t(y*LOCAL_LIGHT_TILE_SIZE)*height/viewh) - 1);
                    int right = min(width, int((int64_t((x+1)*LOCAL_LIGHT_TILE_SIZE)*width + vieww-1)/vieww) + 1);
                    const int bottom = min(height, int((int64_t((y+1)*LOCAL_LIGHT_TILE_SIZE)*height + viewh-1)/viewh) + 1);
                    if(checkerboard)
                    {
                        left /= 2;
                        right = (right + 1)/2;
                    }
                    const int64_t stride = cursors[tile] ? 1 + 7*int64_t(cursors[tile]) : 0;
                    const int64_t extra = stride*(right-left)*(bottom-top);
                    if(extra > int64_t(gridcapacity - words)) return 0;
                    int *header = &grid[headers + 5*tile];
                    header[0] = int(words);
                    header[1] = int(stride);
                    header[2] = left;
                    header[3] = top;
                    header[4] = right-left;
                    words += size_t(extra);
                }
                return words;
            }

            // Keep both frames under the existing SSBO binding. Upload headers and light indices only.
            bool uploadpackedsamples(size_t words, size_t map, size_t headers, int tiles, LightStorage &storage)
            {
                const bool paired = words <= gridcapacity/2;
                size_t base = 0;
                if(paired)
                {
                    if(words > packedslotwords)
                    {
                        const size_t capacity = min(max(words, packedslotwords*2), gridcapacity/2);
                        glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(2*capacity*sizeof(int)), nullptr, GL_STREAM_DRAW);
                        if(glGetError() != GL_NO_ERROR) return false;
                        packedslotwords = capacity;
                        previouspackedtiles = packedside = 0;
                    }
                    base = packedside*packedslotwords;
                }
                else
                {
                    // A dense grid can still share this frame's samples if two slots would exceed the SSBO limit.
                    glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(words*sizeof(int)), nullptr, GL_STREAM_DRAW);
                    if(glGetError() != GL_NO_ERROR) return false;
                    packedslotwords = 0;
                    previouspackedtiles = packedside = 0;
                }
                loopi(tiles) grid[headers + 5*i] += int(base);
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, GLintptr(base*sizeof(int)), GLsizeiptr(grid.size()*sizeof(int)), grid.data());
                const bool uploaded = glGetError() == GL_NO_ERROR;
                loopi(tiles) grid[headers + 5*i] -= int(base);
                if(!uploaded) return false;
                storage.localgridbase = int(base);
                storage.sampletiles = int(base + headers);
                storage.previoussampletiles = previouspackedtiles;
                storage.samplemap = int(base + map);
                if(paired)
                {
                    previouspackedtiles = storage.sampletiles;
                    packedside ^= 1;
                }
                return true;
            }

            bool uploadgrid(size_t words)
            {
                const bool padded = words != grid.size();
                glBufferData_(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(words*sizeof(int)), padded ? nullptr : grid.data(), GL_STREAM_DRAW);
                if(glGetError() != GL_NO_ERROR) return false;
                if(!padded) return true;
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, GLsizeiptr(grid.size()*sizeof(int)), grid.data());
                return glGetError() == GL_NO_ERROR;
            }
        }

        void collectlocalbounds(const GPULight *statics, const GPULight *dynamics, LightStorage &storage)
        {
            bounds.clear();
            if(storage.sunactive) storage.directdemand = directdemand(statics[storage.sunslot].metadata[2]);
            appendbounds(statics, storage.staticcount, 0, storage);
            appendbounds(dynamics, storage.dynamiccount, storage.staticcount, storage);
        }

        const LocalLightBounds *localreceiverbounds(int &count)
        {
            count = int(bounds.size());
            return bounds.data();
        }

        bool buildlocalgrid(LightStorage &storage, uint32_t sunflags, int samplewidth, int sampleheight, bool checkerboard)
        {
            refinedbase = gridtiles = 0;
            recordwords = 0;
            if(!gridcapacity)
            {
                GLint64 bytes = 0;
                glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &bytes);
                gridcapacity = size_t(min(bytes, GLint64(INT_MAX)))/sizeof(int);
            }
            const int width = (vieww + LOCAL_LIGHT_TILE_SIZE - 1)/LOCAL_LIGHT_TILE_SIZE;
            const int height = (viewh + LOCAL_LIGHT_TILE_SIZE - 1)/LOCAL_LIGHT_TILE_SIZE;
            const int cells = width*height;
            if(cells <= 0 || size_t(cells) > gridcapacity/2) return false;

            // Separate starts and ends let the compute pass shorten one list without changing its neighbors.
            grid.assign(2*cells, 0);
            for(const LocalLightBounds &rect : bounds)
                for(int y = rect.y1; y <= rect.y2; ++y)
                    for(int x = rect.x1; x <= rect.x2; ++x) ++grid[2*(y*width + x) + 1];
            size_t end = grid.size();
            cursors.resize(cells);
            loopi(cells)
            {
                const int count = grid[2*i + 1];
                grid[2*i] = cursors[i] = int(end);
                end += count;
                if(end > gridcapacity) return false;
                grid[2*i + 1] = int(end);
            }
            grid.resize(end);
            for(const LocalLightBounds &rect : bounds)
                for(int y = rect.y1; y <= rect.y2; ++y)
                    for(int x = rect.x1; x <= rect.x2; ++x) grid[cursors[y*width + x]++] = rect.slot;

            if(!gridbuffer) glGenBuffers_(1, &gridbuffer);
            if(!gridbuffer) return false;
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, gridbuffer);
            const size_t refine = glDispatchCompute_ && glMemoryBarrier_ && !bounds.empty() &&
                                  !(editmode && fullbright) ? end : 0;
            if(samplewidth && sampleheight && glMemoryBarrier_)
            {
                const int sunrecords = !storage.sunactive || (checkerboard && !(sunflags & SPECULAR)) ? 0 :
                                       (sunflags & DELTA) ? 1 : lightingsamples;
                const size_t words = appendsampletiles(width, height, samplewidth, sampleheight, sunrecords, checkerboard);
                if(words)
                {
                    if(checkerboard)
                    {
                        const size_t mapwords = size_t(samplewidth)*sampleheight;
                        if(mapwords <= gridcapacity - words)
                        {
                            const size_t packedwords = words + mapwords;
                            // Keep the existing previous-frame sample slot when the extra list would displace it.
                            const size_t limit = packedwords <= gridcapacity/2 ? gridcapacity/2 : gridcapacity;
                            if(refine && refine <= limit - packedwords &&
                               uploadpackedsamples(packedwords + refine, words, end, cells, storage))
                                storage.refinedgridbase = storage.localgridbase + int(packedwords);
                            else uploadpackedsamples(packedwords, words, end, cells, storage);
                        }
                    }
                    else
                    {
                        if(refine && refine <= gridcapacity - words && uploadgrid(words + refine))
                        {
                            storage.refinedgridbase = int(words);
                            storage.sampletiles = int(end);
                        }
                        else if(uploadgrid(words)) storage.sampletiles = int(end);
                    }
                    if(storage.sampletiles) recordwords = words - grid.size();
                }
                grid.resize(end);
            }
            if(!checkerboard || !storage.sampletiles)
            {
                packedslotwords = 0;
                previouspackedtiles = packedside = 0;
                if(!storage.sampletiles)
                {
                    if(refine && refine <= gridcapacity - end && uploadgrid(end + refine)) storage.refinedgridbase = int(end);
                    else if(!uploadgrid(end)) return false;
                }
            }
            if(glGetError() != GL_NO_ERROR) return false;
            storage.localgrid = gridbuffer;
            storage.gridwidth = width;
            gridtiles = cells;
            return true;
        }

        void preloadlocaldepthshader(bool multisample)
        {
            if(glDispatchCompute_ && glMemoryBarrier_) localdepthprogram(multisample);
        }

        bool refinelocalgrid(const LightStorage &storage, int samples)
        {
            if(!storage.refinedgridbase) return false;
            const GLuint program = localdepthprogram(samples != 0);
            if(!program) return false;

            const vec axis(cammatrix.a.z, cammatrix.b.z, cammatrix.c.z);
            const vec absolute = vec(axis).abs();
            const vec4 projection(axis.dot(vec(worldmatrix.a)), axis.dot(vec(worldmatrix.b)),
                                  axis.dot(vec(worldmatrix.c)), axis.dot(vec(worldmatrix.d)));
            const vec4 magnitude(absolute.dot(vec(worldmatrix.a).abs()), absolute.dot(vec(worldmatrix.b).abs()),
                                 absolute.dot(vec(worldmatrix.c).abs()), absolute.dot(vec(worldmatrix.d).abs()));
            const profiling::Scope timer(profiling::PHYSICAL_LOCAL_DEPTH);
            GLint previous = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
            glUseProgram_(program);
            glUniform4i_(0, storage.gridwidth, LOCAL_LIGHT_TILE_SIZE, storage.localgridbase, storage.refinedgridbase);
            glUniform3i_(1, vieww, viewh, max(samples, 1));
            glUniform4fv_(2, 1, &projection.x);
            glUniform4fv_(3, 1, &magnitude.x);
            glUniform3fv_(4, 1, &axis.x);
            glUniform2i_(glGetUniformLocation_(program, "physicalLightCounts"), storage.staticcount, storage.dynamiccount);
            if(!gdepthformat) glUniform4f_(5, worldmatrix.a.w, worldmatrix.b.w, worldmatrix.c.w, worldmatrix.d.w);
            else if(gdepthformat == 1) glUniform3f_(6, -float(farplane), -farplane/255.0f, -farplane/(255.0f*255.0f));
            const bool ready = glGetError() == GL_NO_ERROR;
            if(ready) glDispatchCompute_(storage.gridwidth, gridtiles/storage.gridwidth, 1);
            const bool dispatched = ready && glGetError() == GL_NO_ERROR;
            if(dispatched)
            {
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                refinedbase = storage.refinedgridbase;
            }
            glUseProgram_(GLuint(previous));
            return dispatched;
        }

        ICOMMAND(lightinglocaldepthreport, "", (),
        {
            if(!gridtiles || !physical()) return;
            size_t coarse = 0;
            int longest = 0;
            loopi(gridtiles)
            {
                const int count = grid[2*i + 1] - grid[2*i];
                coarse += count;
                longest = max(longest, count);
            }
            if(refinedbase && glGetBufferSubData_)
            {
                size_t refined = 0;
                int refinedlongest = 0;
                GLint previous = 0;
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
                glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, gridbuffer);
                std::vector<int> intervals(2*gridtiles);
                glGetBufferSubData_(GL_SHADER_STORAGE_BUFFER, GLintptr(refinedbase*sizeof(int)), GLsizeiptr(intervals.size()*sizeof(int)),
                                     intervals.data());
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(previous));
                loopi(gridtiles)
                {
                    const int count = intervals[2*i + 1] - intervals[2*i];
                    refined += count;
                    refinedlongest = max(refinedlongest, count);
                }
                conoutf("Local light tile entries %llu -> %llu across %d tiles (longest list %d -> %d).", static_cast<unsigned long long>(coarse),
                         static_cast<unsigned long long>(refined), gridtiles, longest, refinedlongest);
            }
            else conoutf("Local light tile entries %llu across %d tiles (longest list %d). Coarse lists used.",
                          static_cast<unsigned long long>(coarse), gridtiles, longest);
            conoutf("Incident sample storage per frame slot: %llu bytes.", static_cast<unsigned long long>(recordwords*sizeof(int)));
        });

        void releaselocalgrid()
        {
            if(gridbuffer) glDeleteBuffers_(1, &gridbuffer);
            gridbuffer = 0;
            gridcapacity = packedslotwords = 0;
            previouspackedtiles = packedside = 0;
            refinedbase = gridtiles = 0;
            recordwords = 0;
            loopi(2) loopj(4)
            {
                if(depthprograms[i][j]) glDeleteProgram_(depthprograms[i][j]);
                depthprograms[i][j] = 0;
                depthattempted[i][j] = false;
            }
        }
    }
}

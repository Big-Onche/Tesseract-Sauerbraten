#include "../../engine/engine.h"
#include "internal.h"

#include <set>

namespace renderer
{
    namespace raytracing
    {
        static struct UpdateProfile
        {
            uint meshes, instances, dirty, full, partial, rebuilds, refits, tlases, tlasrefits;
            size_t dynamicbytes, uploaded;
            double extractms, buildms, refitms, tlasbuildms, tlasrefitms, uploadms;
        } stats;

        void profilepending(uint dirty)
        {
            stats.dirty = dirty;
        }

        void resetupdateprofile()
        {
            stats = {};
        }

        void profileupdates(const Update &scene, const Update *built, bool toplevel, bool refit, double tlasms, size_t uploaded, double uploadms)
        {
            std::set<const MeshData *> active, dynamic;
            stats.dynamicbytes = 0;
            for(const Instance &instance : scene.instances)
            {
                active.insert(instance.mesh);
                if(instance.mask & PARTICLE_VISIBLE || !dynamic.insert(instance.mesh).second) continue;
                const Scene &geometry = instance.mesh->geometry;
                stats.dynamicbytes += geometry.triangles.size()*sizeof(Triangle) + geometry.layouts[geometry.layout].words.size()*sizeof(uint);
            }
            stats.meshes = uint(active.size());
            stats.instances = uint(scene.instances.size());
            if(built)
            {
                stats.dirty = 0;
                if(built->rebuilds && built->rebuilds == active.size()) ++stats.full;
                else if(!built->dirty.empty()) ++stats.partial;
                stats.rebuilds += built->rebuilds;
                stats.refits += built->refits;
                stats.extractms = built->extractionms;
                stats.buildms = built->buildms;
                stats.refitms = built->refitms;
            }
            if(toplevel)
            {
                if(refit)
                {
                    ++stats.tlasrefits;
                    stats.tlasrefitms = tlasms;
                }
                else
                {
                    ++stats.tlases;
                    stats.tlasbuildms = tlasms;
                }
            }
            if(uploaded)
            {
                stats.uploaded = uploaded;
                stats.uploadms = uploadms;
            }
        }

        const char *profilesummary()
        {
            static string summary;
            formatstring(summary, "RT  %u BLAS  %u instances  %u dirty  %.2f MiB packed  %.2f MiB reserved",
                         stats.meshes, stats.instances, stats.dirty,
                         double(packedgeometrybytes())/(1024*1024), double(bytes())/(1024*1024));
            return summary;
        }

        ICOMMAND(rtupdatestats, "", (),
        {
            conoutf("%s", profilesummary());
            conoutf("RT %u full and %u partial updates, %u BLAS rebuilds and %u refits, %u TLAS rebuilds and %u refits",
                    stats.full, stats.partial, stats.rebuilds, stats.refits, stats.tlases, stats.tlasrefits);
            conoutf("RT latest extraction %.3f ms, BLAS build %.3f ms and refit %.3f ms, TLAS build %.3f ms and refit %.3f ms",
                    stats.extractms, stats.buildms, stats.refitms, stats.tlasbuildms, stats.tlasrefitms);
            conoutf("RT latest upload %.1f KiB in %.3f ms CPU submission, %.2f MiB resident arenas",
                    double(stats.uploaded)/1024, stats.uploadms, double(bytes())/(1024*1024));
            conoutf("RT %.2f MiB dynamic geometry, stack depth bound %u words",
                    double(stats.dynamicbytes)/(1024*1024), traversalstackwords());
        });
    }
}

#include "../../engine/engine.h"
#include "internal.h"
#include "../profiler.h"

#include <set>

namespace renderer
{
    namespace raytracing
    {
        static struct UpdateProfile
        {
            uint meshes, instances, dirty, full, partial, rebuilds, refits, tlases, tlasrefits;
            size_t staticbytes, dynamicbytes, uploaded;
            size_t statictriangles, dynamictriangles;
            double extractms, buildms, refitms, tlasbuildms, tlasrefitms, uploadms;
            double staticupdatems, staticbuildms, staticrefitms;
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
            std::set<const MeshData *> active;
            stats.staticbytes = staticgeometrybytes();
            stats.statictriangles = scene.staticworld ? scene.staticworld->geometry.triangles.size() : 0;
            stats.dynamictriangles = 0;
            for(const Instance &instance : scene.instances)
            {
                if(active.insert(instance.mesh).second) stats.dynamictriangles += instance.mesh->geometry.triangles.size();
            }
            stats.dynamicbytes = packedgeometrybytes() - min(packedgeometrybytes(), stats.staticbytes);
            stats.meshes = uint(active.size());
            stats.instances = uint(scene.instances.size());
            if(built)
            {
                using namespace profiling;
                stats.dirty = 0;
                const size_t structures = active.size() + (stats.statictriangles != 0);
                if(built->rebuilds && built->rebuilds == structures) ++stats.full;
                else if(!built->dirty.empty()) ++stats.partial;
                stats.rebuilds += built->rebuilds;
                stats.refits += built->refits;
                stats.extractms = built->extractionms;
                stats.buildms = built->buildms;
                stats.refitms = built->refitms;
                if(built->staticupdatems > 0)
                {
                    stats.staticupdatems = built->staticupdatems;
                    stats.staticbuildms = built->staticbuildms;
                    stats.staticrefitms = built->staticrefitms;
                    record(track(RT_STATIC_UPDATE_CPU), RT_STATIC_UPDATE_CPU, built->staticupdatems);
                }
                const double instancedms = built->buildms + built->refitms - built->staticbuildms - built->staticrefitms;
                if(instancedms > 0) record(track(RT_BLAS_UPDATE_CPU), RT_BLAS_UPDATE_CPU, instancedms);
            }
            if(toplevel)
            {
                using namespace profiling;
                record(track(RT_TLAS_UPDATE_CPU), RT_TLAS_UPDATE_CPU, tlasms);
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
                using namespace profiling;
                stats.uploaded = uploaded;
                stats.uploadms = uploadms;
                record(track(RT_UPLOAD_CPU), RT_UPLOAD_CPU, uploadms);
            }
        }

        const char *profilesummary()
        {
            static string summary;
            formatstring(summary, "RT  %u dynamic BLAS  %u instances  %u dirty  static %llu tris / %.2f MiB  dynamic %llu tris / %.2f MiB"
                         "  triangle SSBO %.2f MiB",
                         stats.meshes, stats.instances, stats.dirty,
                         static_cast<unsigned long long>(stats.statictriangles), double(stats.staticbytes)/(1024*1024),
                         static_cast<unsigned long long>(stats.dynamictriangles), double(stats.dynamicbytes)/(1024*1024),
                         double(trianglebufferbytes())/(1024*1024));
            return summary;
        }

        ICOMMAND(rtupdatestats, "", (),
        {
            conoutf("%s", profilesummary());
            conoutf("RT %u full and %u partial updates, %u BLAS rebuilds and %u refits, %u TLAS rebuilds and %u refits",
                    stats.full, stats.partial, stats.rebuilds, stats.refits, stats.tlases, stats.tlasrefits);
            conoutf("RT latest extraction %.3f ms, BLAS build %.3f ms and refit %.3f ms, TLAS build %.3f ms and refit %.3f ms",
                    stats.extractms, stats.buildms, stats.refitms, stats.tlasbuildms, stats.tlasrefitms);
            conoutf("RT latest global static update %.3f ms, including build %.3f ms and refit attempts %.3f ms",
                    stats.staticupdatems, stats.staticbuildms, stats.staticrefitms);
            conoutf("RT latest upload %.1f KiB in %.3f ms CPU submission, %.2f MiB resident arenas",
                    double(stats.uploaded)/1024, stats.uploadms, double(bytes())/(1024*1024));
            conoutf("RT stack depth bound %u words", traversalstackwords());
        });
    }
}

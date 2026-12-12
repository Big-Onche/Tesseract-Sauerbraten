#include "lighttypes.h"
#include "lightprofile.h"
#include "deferred.h"
#include "../shadows/shadowresources.h"
#include "../particles/particles.h"

int spotlights = 0, nospeclights = 0, smalphalights = 0;

namespace renderer
{
    namespace lighting
    {
        void updatelegacyentitylight(const extentity &e, bool add)
        {
            switch(e.type)
            {
                case ET_LIGHT:
                    if(e.attr5&L_NOSPEC) { if(!(add ? nospeclights++ : --nospeclights)) cleardeferredlightshaders(); }
                    if(e.attr5&L_SMALPHA)
                    {
                        if(!(add ? smalphalights++ : --smalphalights)) cleardeferredlightshaders();
                    }
                    break;
                case ET_SPOTLIGHT: if(!(add ? spotlights++ : --spotlights)) cleardeferredlightshaders(); break;
            }
        }

        void resetlegacyentitylights()
        {
            spotlights = 0;
            nospeclights = 0;
            smalphalights = 0;
        }
    }
}

static uint lightnoisehash(uint value)
{
    value ^= value >> 16;
    value *= 0x7FEB352DU;
    value ^= value >> 15;
    value *= 0x846CA68BU;
    return value ^ (value >> 16);
}

static float lightnoisevalue(uint tick, uint seed)
{
    return float(lightnoisehash(tick ^ lightnoisehash(seed)) >> 8)*(2.0f/16777215.0f) - 1.0f;
}

static float lightsmooth(float t)
{
    t = clamp(t, 0.0f, 1.0f);
    return t*t*(3 - 2*t);
}

static float lightwave(double cycles, uint seed, float noise)
{
    double tick = floor(cycles);
    float fraction = float(cycles-tick), blend = lightsmooth(fraction);
    uint index = uint(tick);
    float a = lightnoisevalue(index, seed), b = lightnoisevalue(index+1, seed);
    float phase = float(lightnoisehash(seed) >> 8)/16777216.0f;
    float periodic = sinf(2*M_PI*(fraction+phase));
    return periodic*(1-noise) + (a+(b-a)*blend)*noise;
}

animatedlightstate evaluatelight(const extentity &e, int millis)
{
    const lightanimation &a = e.animation;
    // Use the simulation clock, never per-pass wall time or mutable RNG state.
    double seconds = max(millis, 0)/1000.0;
    float intensity = a.intensity;
    if(a.flickeramp > 0 && a.flickerfrequency > 0)
        intensity *= max(0.0f, 1 + a.flickeramp*lightwave(seconds*a.flickerfrequency, uint(a.flickerseed), a.flickernoise));
    if(a.blinkfrequency > 0)
    {
        double cycles = seconds*a.blinkfrequency + a.blinkphase;
        float phase = float(cycles-floor(cycles)), blink;
        if(a.blinkduty <= 0) blink = 0;
        else if(a.blinkduty >= 1) blink = 1;
        else if(a.blinkfade <= 0) blink = phase < a.blinkduty ? 1 : 0;
        else
        {
            float fade = min(a.blinkfade, a.blinkduty*0.5f);
            blink = lightsmooth(phase/fade)*lightsmooth((a.blinkduty-phase)/fade);
        }
        intensity *= blink;
    }
    if(a.sineperiod > 0)
    {
        float minimum = min(a.sineminimum, a.sinemaximum), maximum = max(a.sineminimum, a.sinemaximum);
        float wave = 0.5f + 0.5f*sinf(float(2*M_PI*seconds/a.sineperiod));
        intensity *= minimum + (maximum-minimum)*wave;
    }
    animatedlightstate state;
    state.o = e.o;
    state.intensity = intensity;
    if(a.offsetamp > 0 && a.offsetfrequency > 0) loopi(3)
    {
        float offset = a.offsetamp*a.offsetaxes[i]*
                       lightwave(seconds*a.offsetfrequency, uint(a.offsetseed)+0x9E3779B9U*(i+1), a.offsetnoise);
        // Quantize the shared source, not just its shadows, so tiny changes can reuse the exact cached map.
        if(a.offsetquantize > 0) offset = floorf(offset/a.offsetquantize+0.5f)*a.offsetquantize;
        state.o[i] += offset;
    }
    state.color = vec(e.attr2, e.attr3, e.attr4).max(0).mul(intensity);
    state.secondarycolor = vec((e.secondary.color >> 16)&0xFF, (e.secondary.color >> 8)&0xFF, e.secondary.color&0xFF).mul(intensity);
    return state;
}

VAR(lightsvisible, 1, 0, 0);
VAR(lightsoccluded, 1, 0, 0);
VAR(lightboundculled, 1, 0, 0);
VARN(lightbatches, lightbatchesused, 1, 0, 0);
VARN(lightbatchrects, lightbatchrectsused, 1, 0, 0);
VARN(lightbatchstacks, lightbatchstacksused, 1, 0, 0);

VARF(lighttilebatch, 0, MAXLIGHTTILEBATCH, MAXLIGHTTILEBATCH, cleardeferredlightshaders());
VARF(batchsunlight, 0, 2, 2, cleardeferredlightshaders());

static inline void htrecycle(lightbatch &l)
{
    l.reset();
}

static inline uint hthash(const lightbatchkey &l)
{
    uint h = 0;
    loopi(l.numlights) h = ((h<<8)+h)^l.lights[i];
    return h;
}

static inline bool htcmp(const lightbatchkey &x, const lightbatchkey &y)
{
    return x.flags == y.flags &&
           x.numlights == y.numlights &&
           (!x.numlights || !memcmp(x.lights, y.lights, x.numlights*sizeof(x.lights[0])));
}

vector<lightinfo> lights;
vector<int> lightorder;
static hashset<lightbatch> lightbatcher(128);
vector<lightbatch *> lightbatches;

static inline bool sortlights(int x, int y)
{
    const lightinfo &xl = lights[x], &yl = lights[y];
    if(!xl.spot) { if(yl.spot) return true; }
    else if(!yl.spot) return false;
    if(!xl.noshadow()) { if(yl.noshadow()) return true; }
    else if(!yl.noshadow()) return false;
    if(xl.sz1 < yl.sz1) return true;
    else if(xl.sz1 > yl.sz1) return false;
    return xl.dist - xl.radius < yl.dist - yl.radius;
}

VAR(lighttilealignw, 1, 16, 256);
VAR(lighttilealignh, 1, 16, 256);
VARN(lighttilew, lighttilemaxw, 1, 10, LIGHTTILE_MAXW);
VARN(lighttileh, lighttilemaxh, 1, 10, LIGHTTILE_MAXH);

int lighttilew = 0, lighttileh = 0, lighttilevieww = 0, lighttileviewh = 0;

void calctilesize()
{
    lighttilevieww = (vieww + lighttilealignw - 1)/lighttilealignw;
    lighttileviewh = (viewh + lighttilealignh - 1)/lighttilealignh;
    lighttilew = min(lighttilevieww, lighttilemaxw);
    lighttileh = min(lighttileviewh, lighttilemaxh);
}

VAR(oqlights, 0, 1, 1);
VAR(debuglightscissor, 0, 0, 1);

void viewlightscissor()
{
    vector<extentity *> &ents = entities::getents();
    gle::defvertex(2);
    loopv(entgroup)
    {
        int idx = entgroup[i];
        if(ents.inrange(idx) && ents[idx]->type == ET_LIGHT)
        {
            loopvj(lights) if(lights[j].ent == idx)
            {
                lightinfo &l = lights[j];
                if(!l.validscissor()) break;
                gle::colorf(l.color.x/255, l.color.y/255, l.color.z/255);
                float x1 = (l.sx1+1)/2*hudw, x2 = (l.sx2+1)/2*hudw,
                      y1 = (1-l.sy1)/2*hudh, y2 = (1-l.sy2)/2*hudh;
                gle::begin(GL_TRIANGLE_STRIP);
                gle::attribf(x1, y1);
                gle::attribf(x2, y1);
                gle::attribf(x1, y2);
                gle::attribf(x2, y2);
                gle::end();
            }
        }
    }
}

VARR(keeplargelights, 0 , 0, 1);

void resetlights()
{
    lightparamcalculations = lightparamreuses = lightboundculled = lightshadowmeshused = lightshadowfaces = 0;
    // Cache keys still refer to the outgoing view's collected lights.
    rebuildshadowcache();

    lights.setsize(0);
    lightorder.setsize(0);

    resetshadowatlas();

    calctilesize();
}

void collectlights()
{
    lightdebug::scope lighttimer(lightdebug::COLLECT);
    if(lights.length()) return;
    timer *collecttimer = begintimer("light collection", false);

    // point lights processed here
    const vector<extentity *> &ents = entities::getents();
    if(!editmode || !fullbright) loopv(ents)
    {
        const extentity *e = ents[i];
        if(e->type != ET_LIGHT || e->attr1 <= 0) continue;
        if(e->attr1 > 1250 && !keeplargelights)
        {
            // Skip oversized local lights. Maps can configure sunlight directly.
            static bool warned = false;
            if(!warned)
            {
                conoutf(CON_WARN, "Warning: Ignoring light at %f, %f, %f (radius > 1250 (%d))", e->o.x, e->o.y, e->o.z, e->attr1);
                warned = true;
            }
            continue;
        }

        if(smviscull)
        {
            float bounds = e->attr1 + lightmovementbounds(*e).magnitude();
            if(isfoggedsphere(bounds, e->o) || pvsoccludedsphere(e->o, bounds))
            {
                lightboundculled++;
                continue;
            }
        }

        lightinfo candidate(i, *e);
        if(candidate.color.iszero() && (candidate.secondaryradius <= 0 || candidate.secondarycolor.iszero())) continue;
        if(smviscull && candidate.o != e->o)
        {
            if(isfoggedsphere(candidate.radius, candidate.o)) continue;
            if(pvsoccludedsphere(candidate.o, candidate.radius)) continue;
        }

        candidate.calcscissor();
        lightinfo &l = lights.add(candidate);
        if(l.validscissor()) lightorder.add(lights.length()-1);
    }

    int numdynlights = 0;
    if(!drawtex)
    {
        updatedynlights();
        numdynlights = finddynlights();
    }
    loopi(numdynlights)
    {
        vec o, color, dir;
        float radius;
        int spot, flags;
        if(!getdynlight(i, o, radius, color, dir, spot, flags)) continue;

        lightinfo &l = lights.add(lightinfo(o, vec(color).mul(255).max(0), radius, flags, dir, spot));
        if(l.validscissor()) lightorder.add(lights.length()-1);
    }

    lightorder.sort(sortlights);

    bool queried = false;
    if(!drawtex && smquery && oqfrags && oqlights) loopv(lightorder)
    {
        int idx = lightorder[i];
        lightinfo &l = lights[idx];
        if(l.noshadow() || l.radius >= worldsize) continue;
        vec bbmin, bbmax;
        l.calcbb(bbmin, bbmax);
        if(!camera1->o.insidebb(bbmin, bbmax, 2))
        {
            l.query = newquery(&l);
            if(l.query)
            {
                if(!queried)
                {
                    startbb(false);
                    queried = true;
                }
                startquery(l.query);
                ivec bo(bbmin), br = ivec(bbmax).sub(bo).add(1);
                drawbb(bo, br);
                endquery(l.query);
            }
        }
    }
    if(queried)
    {
        endbb(false);
        glFlush();
    }


    reservecachedlightshadows();
    endtimer(collecttimer);
}

struct batchrect : lightrect
{
    uchar group;
    ushort idx;

    batchrect() {}
    batchrect(const lightinfo &l, ushort idx)
      : lightrect(l),
        group((l.shadowmap < 0 ? BF_NOSHADOW : (shadowmaps[l.shadowmap].transparent ? BF_SMALPHA : 0)) | (l.spot > 0 ? BF_SPOTLIGHT : 0)),
        idx(idx)
    {}
};

struct batchstack : lightrect
{
    ushort offset, numrects;
    uchar flags;

    batchstack() {}
    batchstack(uchar x1, uchar y1, uchar x2, uchar y2, ushort offset, ushort numrects, uchar flags = 0)
        : lightrect(x1, y1, x2, y2), offset(offset), numrects(numrects), flags(flags) {}
};

static vector<batchrect> batchrects;

void marklightbatchalphashadow(ushort batch)
{
    if(batchrects.inrange(batch)) batchrects[batch].group |= BF_SMALPHA;
}

static void batchlights(const batchstack &initstack)
{
    batchstack stack[32];
    size_t numstack = 1;
    stack[0] = initstack;

    while(numstack > 0)
    {
        batchstack s = stack[--numstack];
        if(numstack + 5 > sizeof(stack)/sizeof(stack[0])) { batchlights(s); continue; }

        ++lightbatchstacksused;
        int groups[BF_NOSUN] = { 0 };
        lightrect split(s);
        ushort splitidx = USHRT_MAX;
        int outside = s.offset, inside = s.offset + s.numrects;
        for(int i = outside; i < inside; ++i)
        {
            const batchrect &r = batchrects[i];
            if(r.outside(s))
            {
                if(i != outside) swap(batchrects[i], batchrects[outside]);
                ++outside;
            }
            else if(s.inside(r))
            {
                ++groups[r.group];
                swap(batchrects[i--], batchrects[--inside]);
            }
            else if(r.idx < splitidx) { split = r; splitidx = r.idx; }
        }

        uchar flags = s.flags;
        int batched = s.offset + s.numrects;
        loop(g, BF_NOSUN) while(groups[g] >= lighttilebatch || (inside == outside && (groups[g] || !(flags & BF_NOSUN))))
        {
            lightbatchkey key;
            key.flags = flags | g;
            flags |= BF_NOSUN;

            int n = min(groups[g], lighttilebatch);
            groups[g] -= n;
            key.numlights = n;
            loopi(n)
            {
                int best = -1;
                ushort bestidx = USHRT_MAX;
                for(int j = inside; j < batched; ++j)
                {
                    const batchrect &r = batchrects[j];
                    if(r.group == g && r.idx < bestidx)
                    {
                        best = j;
                        bestidx = r.idx;
                    }
                }
                key.lights[i] = lightorder[bestidx];
                swap(batchrects[best], batchrects[--batched]);
            }

            lightbatch &batch = lightbatcher[key];
            if(batch.rects.empty())
            {
                (lightbatchkey &)batch = key;
                lightbatches.add(&batch);
            }
            batch.rects.add(s);
            ++lightbatchrectsused;
        }

        if(splitidx != USHRT_MAX)
        {
            int numoverlap = batched - outside;
            split.intersect(s);

            if(split.y1 > s.y1) stack[numstack++] = batchstack(s.x1, s.y1, s.x2, split.y1, outside, numoverlap, flags);

            if(split.x1 > s.x1) stack[numstack++] = batchstack(s.x1, split.y1, split.x1, split.y2, outside, numoverlap, flags);
            stack[numstack++] = batchstack(split.x1, split.y1, split.x2, split.y2, outside, numoverlap, flags);
            if(split.x2 < s.x2) stack[numstack++] = batchstack(split.x2, split.y1, s.x2, split.y2, outside, numoverlap, flags);

            if(split.y2 < s.y2) stack[numstack++] = batchstack(s.x1, split.y2, s.x2, s.y2, outside, numoverlap, flags);
        }
    }
}

static inline bool sortlightbatches(const lightbatch *x, const lightbatch *y)
{
    if(x->flags < y->flags) return true;
    if(x->flags > y->flags) return false;
    return x->numlights > y->numlights;
}

void batchlights()
{
    lightdebug::scope lighttimer(lightdebug::BATCH);
    lightbatches.setsize(0);
    lightbatchstacksused = 0;
    lightbatchrectsused = 0;

    if(lighttilebatch && drawtex != DRAWTEX_MINIMAP)
    {
        lightbatcher.recycle();
        batchlights(batchstack(0, 0, lighttilew, lighttileh, 0, batchrects.length()));
        lightbatches.sort(sortlightbatches);
    }

    lightbatchesused = lightbatches.length();
}

void packlights()
{
    lightdebug::scope lighttimer(lightdebug::PACK);
    lightsvisible = lightsoccluded = 0;
    lightpassesused = 0;
    batchrects.setsize(0);

    const bool deferlocals = renderer::lighting::physical() && !debugshadowatlas && !smnoshadow;
    // Opaque model lists and particle submissions are complete by the time the atlas is packed.
    bool checkedconsumers = false, particles = false;
    float sx1 = 1, sy1 = 1, sx2 = -1, sy2 = -1;
    auto includereceivers = [&](float x1, float y1, float x2, float y2)
    {
        if(x1 >= x2 || y1 >= y2) return;
        sx1 = min(sx1, x1);
        sy1 = min(sy1, y1);
        sx2 = max(sx2, x2);
        sy2 = max(sy2, y2);
    };

    loopv(lightorder)
    {
        int idx = lightorder[i];
        lightinfo &l = lights[idx];
        if(l.checkquery())
        {
            if(l.shadowmap >= 0)
            {
                shadowmaps[l.shadowmap].light = -1;
                l.shadowmap = -1;
            }
            l.batched = ~0;
            lightsoccluded++;
            continue;
        }

        bool needsmap = !l.noshadow() && !smnoshadow && l.shadowmap < 0;
        if(needsmap && deferlocals && deferlocalshadows(l))
        {
            if(!checkedconsumers)
            {
                checkedconsumers = true;
                particles = renderer::particles::needslocalpointshadows();
                includereceivers(transmdlsx1, transmdlsy1, transmdlsx2, transmdlsy2);
                if(findalphavas()) includereceivers(alphafrontsx1, alphafrontsy1, alphafrontsx2, alphafrontsy2);
                if(findmaterials())
                {
                    includereceivers(matliquidsx1, matliquidsy1, matliquidsx2, matliquidsy2);
                    includereceivers(matsolidsx1, matsolidsy1, matsolidsx2, matsolidsy2);
                }
            }
            needsmap = particles || (l.sx1 < sx2 && l.sx2 > sx1 && l.sy1 < sy2 && l.sy2 > sy1);
        }
        if(needsmap) allocatelightshadow(l, idx);

        l.batched = batchrects.length();
        batchrects.add(batchrect(l, i));
    }

    lightsvisible = lightorder.length() - lightsoccluded;
}

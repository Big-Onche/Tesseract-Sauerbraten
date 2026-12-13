CXXFLAGS= -O3 -fomit-frame-pointer -ffast-math -std=c++17
override CXXFLAGS+= -Wall -fsigned-char -fno-exceptions -fno-rtti

PLATFORM= $(shell uname -s | tr '[:lower:]' '[:upper:]')
PLATFORM_ARCH= $(shell uname -m)
PLATFORM_PREFIX= native
ifdef OS
    ifeq ($(OS),Windows_NT)
        PLATFORM = MINGW
    endif
endif

INCLUDES= -Ishared -Iengine -Igame -Irenderer -Ienet/include

STRIP=
ifeq (,$(findstring -g,$(CXXFLAGS)))
ifeq (,$(findstring -pg,$(CXXFLAGS)))
  STRIP=strip
endif
endif

MV=mv

ifneq (,$(findstring MINGW,$(PLATFORM)))
WINDRES= windres
ifneq (,$(findstring 64,$(PLATFORM)))
ifneq (,$(findstring CROSS,$(PLATFORM)))
  CXX=x86_64-w64-mingw32-g++
  WINDRES=x86_64-w64-mingw32-windres
ifneq (,$(STRIP))
  STRIP=x86_64-w64-mingw32-strip
endif
endif
WINLIB=lib64
WINBIN=../binaries/windows
override CXX+= -m64
override WINDRES+= -F pe-x86-64
else
ifneq (,$(findstring CROSS,$(PLATFORM)))
  CXX=i686-w64-mingw32-g++
  WINDRES=i686-w64-mingw32-windres
ifneq (,$(STRIP))
  STRIP=i686-w64-mingw32-strip
endif
endif
WINLIB=lib
WINBIN=../binaries/windows
override CXX+= -m32
override WINDRES+= -F pe-i386
endif
CLIENT_INCLUDES= $(INCLUDES) -Iinclude
STD_LIBS= -static-libgcc -static-libstdc++
CLIENT_LIBS= -mwindows $(STD_LIBS) -L$(WINLIB) -lSDL2 -lSDL2_image -lOpenAL32 -lsndfile -l:zdll.lib -lopengl32 -lenet -lws2_32 -lwinmm
else	
ifneq (,$(findstring DARWIN,$(PLATFORM)))
OSXMIN= 10.9
override CC+= -arch x86_64 -mmacosx-version-min=$(OSXMIN)
override CXX+= -arch x86_64 -mmacosx-version-min=$(OSXMIN)
CLIENT_INCLUDES= $(INCLUDES) -Iinclude
CLIENT_LIBS= -F../sauerbraten.app/Contents/Frameworks/ -framework SDL2 -framework SDL2_image
CLIENT_LIBS+= -framework OpenAL -lsndfile -framework CoreAudio -framework AudioToolbox
CLIENT_LIBS+= -framework AudioUnit -framework OpenGL -framework Cocoa -lz -Lenet -lenet
else
CLIENT_INCLUDES= $(INCLUDES) -Iinclude -I/usr/X11R6/include `sdl2-config --cflags`
CLIENT_LIBS= -Lenet -lenet -L/usr/X11R6/lib -lX11 `sdl2-config --libs` -lSDL2_image -lopenal -lsndfile -lz -lGL
endif
endif
ifeq ($(PLATFORM),LINUX)
CLIENT_LIBS+= -lrt -pthread
else
ifneq (,$(findstring GNU,$(PLATFORM))) 
CLIENT_LIBS+= -lrt 
endif 
endif

CLIENT_OBJS= \
	shared/crypto.o \
	shared/geom.o \
	shared/glemu.o \
	shared/stream.o \
	shared/tools.o \
	shared/zip.o \
	engine/aa.o \
	engine/acoustics.o \
	engine/bih.o \
	engine/blend.o \
	engine/client.o	\
	engine/clouds.o \
	engine/command.o \
	engine/console.o \
	engine/grass.o \
	engine/godrays.o \
	engine/light.o \
	engine/lensflare.o \
	engine/main.o \
	engine/material.o \
	engine/menus.o \
	engine/movie.o \
	engine/normal.o	\
	engine/octa.o \
	engine/octaedit.o \
	engine/octarender.o \
	engine/physics.o \
	engine/pvs.o \
	engine/rendergl.o \
	renderer/renderlights.o \
	engine/rendermodel.o \
	engine/renderparticles.o \
	engine/rendersky.o \
	engine/rendertext.o \
	renderer/renderva.o \
	engine/server.o	\
	engine/serverbrowser.o \
	engine/shader.o \
	engine/sound.o \
	engine/stain.o \
	engine/texture.o \
	engine/ui.o \
	engine/water.o \
	engine/world.o \
	engine/worldio.o \
	renderer/bloom.o \
	renderer/hmm.o \
	renderer/impactfx.o \
	renderer/lighting/lighting.o \
	renderer/lighting/lights.o \
	renderer/lighting/direct.o \
	renderer/lighting/deferred.o \
	renderer/lighting/dynlights.o \
	renderer/lighting/lightculling.o \
	renderer/shadows/shadows.o \
	renderer/shadows/shadowgeometry.o \
	renderer/lighting/gi/gi.o \
	renderer/lighting/baking/worlddebug.o \
	renderer/lighting/baking/lightmap.o \
	renderer/lighting/baking/lightmapuv.o \
	renderer/lighting/baking/lightmapatlas.o \
	renderer/lighting/baking/lightmapsurface.o \
	renderer/lighting/baking/lightmapdebug.o \
	renderer/lighting/baking/skybake.o \
	renderer/lighting/probes/probes.o \
	renderer/lighting/temporal.o \
	renderer/lighting/sampling.o \
	renderer/raytracing/visibility.o \
	renderer/lighting/sun.o \
	renderer/lighting/point.o \
	renderer/lighting/spot.o \
	renderer/lighting/area.o \
	renderer/lighting/sky.o \
	renderer/raytracing/raytracing.o \
	renderer/raytracing/bvh.o \
	renderer/raytracing/blas.o \
	renderer/raytracing/scene.o \
	renderer/raytracing/profiling.o \
	renderer/raytracing/updates.o \
	renderer/raytracing/tlas.o \
	renderer/raytracing/materials.o \
	renderer/raytracing/debug.o \
	renderer/raytracing/reflections.o \
	renderer/raytracing/temporal.o \
	renderer/raytracing/spatial.o \
	renderer/raytracing/dispatch.o \
	renderer/raytracing/benchmark.o \
	renderer/particles/collisionmaterials.o \
	renderer/cortao.o \
	renderer/particles/particles.o \
	renderer/particles/pool.o \
	renderer/particles/shaders.o \
	renderer/particles/materials.o \
	renderer/particles/emitters.o \
	renderer/particles/definitions.o \
	renderer/particles/legacy.o \
	renderer/particles/simulation.o \
	renderer/particles/trails.o \
	renderer/particles/physics.o \
	renderer/particles/collisions.o \
	renderer/particles/sorting.o \
	renderer/particles/rendering.o \
	renderer/particles/transparency.o \
	renderer/particles/composition.o \
	renderer/particles/distortion.o \
	renderer/particles/lighting.o \
	renderer/particles/shadows.o \
	renderer/particles/commands.o \
	renderer/particles/debug.o \
	renderer/particles/profiler.o \
	renderer/profiler.o \
	renderer/pbr.o \
	renderer/renderer.o \
	renderer/skylight.o \
	renderer/tonemap.o \
	renderer/volumetrics.o \
	game/ai.o \
	game/client.o \
	game/entities.o \
	game/game.o \
	game/render.o \
	game/scoreboard.o \
	game/server.o \
	game/waypoint.o \
	game/monster.o \
	game/movable.o \
	game/weapon.o

CLIENT_PCH= shared/cube.h.gch engine/engine.h.gch game/game.h.gch

SERVER_INCLUDES= -DSTANDALONE -Istandalone/shared -Istandalone/engine -Istandalone/game $(INCLUDES)
ifneq (,$(findstring MINGW,$(PLATFORM)))
SERVER_INCLUDES+= -Iinclude
SERVER_LIBS= -mwindows $(STD_LIBS) -L$(WINBIN) -L$(WINLIB) -lzlib1 -lenet -lws2_32 -lwinmm
MASTER_LIBS= $(STD_LIBS) -L$(WINBIN) -L$(WINLIB) -lzlib1 -lenet -lws2_32 -lwinmm
else
SERVER_LIBS= -Lenet -lenet -lz
MASTER_LIBS= $(SERVER_LIBS)
endif

SERVER_OBJS= \
	standalone/shared/crypto.o \
	standalone/shared/stream.o \
	standalone/shared/tools.o \
	standalone/engine/command.o \
	standalone/engine/server.o \
	standalone/engine/worldio.o \
	standalone/game/entities.o \
	standalone/game/server.o

SERVER_PCH= standalone/shared/cube.h.gch standalone/engine/engine.h.gch standalone/game/game.h.gch

MASTER_OBJS= \
	standalone/shared/crypto.o \
	standalone/shared/stream.o \
	standalone/shared/tools.o \
	standalone/engine/command.o \
	standalone/engine/master.o

SERVER_MASTER_OBJS= $(SERVER_OBJS) $(filter-out $(SERVER_OBJS),$(MASTER_OBJS))

default: client

all: client

clean:
	-$(RM) $(CLIENT_PCH) $(CLIENT_OBJS) $(SERVER_PCH) $(SERVER_MASTER_OBJS) sauerract sauerract_server sauerract_master

fixspace:
	sed -i 's/[ \t]*$$//; :rep; s/^\([ ]*\)\t/\1    /g; trep' shared/*.c shared/*.cpp shared/*.h engine/*.cpp engine/*.h game/*.cpp game/*.h

$(filter-out shared/%,$(CLIENT_PCH)): $(filter shared/%,$(CLIENT_PCH))
$(CLIENT_PCH): %.h.gch: %.h
	$(CXX) $(CXXFLAGS) -x c++-header -o $@.tmp $<
	$(MV) $@.tmp $@

$(CLIENT_OBJS): CXXFLAGS += $(CLIENT_INCLUDES)
$(filter shared/%,$(CLIENT_OBJS)): $(filter shared/%,$(CLIENT_PCH))
$(filter engine/%,$(CLIENT_OBJS)): $(filter engine/%,$(CLIENT_PCH))
$(filter renderer/%,$(CLIENT_OBJS)): $(filter engine/%,$(CLIENT_PCH))
$(filter game/%,$(CLIENT_OBJS)): $(filter game/%,$(CLIENT_PCH))

engine/octaedit.o engine/octarender.o renderer/renderlights.o engine/rendersky.o engine/world.o \
renderer/skylight.o renderer/volumetrics.o: renderer/skylight.h

$(filter-out standalone/shared/%,$(SERVER_PCH)): $(filter standalone/shared/%,$(SERVER_PCH))
$(SERVER_PCH): standalone/%.h.gch: %.h
	$(CXX) $(CXXFLAGS) -x c++-header -o $@.tmp $<
	$(MV) $@.tmp $@

$(SERVER_MASTER_OBJS): CXXFLAGS += $(SERVER_INCLUDES)
$(filter standalone/shared/%,$(SERVER_MASTER_OBJS)): $(filter standalone/shared/%,$(SERVER_PCH))
$(filter standalone/engine/%,$(SERVER_MASTER_OBJS)): $(filter standalone/engine/%,$(SERVER_PCH))
$(filter standalone/game/%,$(SERVER_MASTER_OBJS)): $(filter standalone/game/%,$(SERVER_PCH))

$(SERVER_MASTER_OBJS): standalone/%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

ifneq (,$(findstring MINGW,$(PLATFORM)))
client: $(CLIENT_OBJS)
	$(WINDRES) -I vcpp -i vcpp/mingw.rc -J rc -o vcpp/mingw.res -O coff 
	$(CXX) $(CXXFLAGS) -o $(WINBIN)/sauerract.exe vcpp/mingw.res $(CLIENT_OBJS) $(CLIENT_LIBS)

server: $(SERVER_OBJS)
	$(WINDRES) -I vcpp -i vcpp/mingw.rc -J rc -o vcpp/mingw.res -O coff
	$(CXX) $(CXXFLAGS) -o $(WINBIN)/sauerract_server.exe vcpp/mingw.res $(SERVER_OBJS) $(SERVER_LIBS)

master: $(MASTER_OBJS)
	$(CXX) $(CXXFLAGS) -o $(WINBIN)/sauerract_master.exe $(MASTER_OBJS) $(MASTER_LIBS)

install: all
else
client:	libenet $(CLIENT_OBJS)
ifneq (,$(findstring DARWIN,$(PLATFORM)))
	$(CXX) $(CXXFLAGS) -o ../binaries/mac/sauerract $(CLIENT_OBJS) $(CLIENT_LIBS)
else
	$(CXX) $(CXXFLAGS) -o ../binaries/linux/sauerract $(CLIENT_OBJS) $(CLIENT_LIBS)
endif
ifneq (,$(findstring DARWIN,$(PLATFORM)))
	install_name_tool -add_rpath @executable_path/../Frameworks ../binaries/mac/sauerract
endif

server:	libenet $(SERVER_OBJS)
	$(CXX) $(CXXFLAGS) -o sauerract_server $(SERVER_OBJS) $(SERVER_LIBS)
	
master: libenet $(MASTER_OBJS)
	$(CXX) $(CXXFLAGS) -o sauerract_master $(MASTER_OBJS) $(MASTER_LIBS)

shared/tessfont.o: shared/tessfont.c
	$(CXX) $(CXXFLAGS) -c -o $@ $< `freetype-config --cflags`

tessfont: shared/tessfont.o
	$(CXX) $(CXXFLAGS) -o tessfont shared/tessfont.o `freetype-config --libs` -lz

install: client
endif

enet/libenet.a:
	$(MAKE) -C enet
libenet: enet/libenet.a

depend:
	makedepend -Y -Ishared -Iengine -Igame -Irenderer \
		$(patsubst %.o,%.cpp,$(CLIENT_OBJS))
	makedepend -a -o.h.gch -Y -Ishared -Iengine -Igame $(CLIENT_PCH:.h.gch=.h)
	makedepend -a -pstandalone/ -Y -DSTANDALONE -Ishared -Iengine -Igame $(SERVER_MASTER_OBJS:standalone/%.o=%.cpp)
	makedepend -a -pstandalone/ -o.h.gch -Y -DSTANDALONE -Ishared -Iengine -Igame $(SERVER_PCH:standalone/%.h.gch=%.h)

# DO NOT DELETE

shared/crypto.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/crypto.o: shared/command.h shared/glexts.h shared/glemu.h
shared/crypto.o: shared/iengine.h shared/igame.h
shared/geom.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/geom.o: shared/command.h shared/glexts.h shared/glemu.h
shared/geom.o: shared/iengine.h shared/igame.h
shared/glemu.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/glemu.o: shared/command.h shared/glexts.h shared/glemu.h
shared/glemu.o: shared/iengine.h shared/igame.h
shared/stream.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/stream.o: shared/command.h shared/glexts.h shared/glemu.h
shared/stream.o: shared/iengine.h shared/igame.h
shared/tools.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/tools.o: shared/command.h shared/glexts.h shared/glemu.h
shared/tools.o: shared/iengine.h shared/igame.h
shared/zip.o: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
shared/zip.o: shared/command.h shared/glexts.h shared/glemu.h
shared/zip.o: shared/iengine.h shared/igame.h
engine/aa.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/aa.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/aa.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/aa.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/bih.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/bih.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/bih.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/bih.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/blend.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/blend.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/blend.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/blend.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/client.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/client.o: shared/ents.h shared/command.h shared/glexts.h
engine/client.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/client.o: engine/world.h engine/octa.h engine/light.h engine/texture.h
engine/client.o: engine/bih.h engine/model.h
engine/command.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/command.o: shared/ents.h shared/command.h shared/glexts.h
engine/command.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/command.o: engine/world.h engine/octa.h engine/light.h
engine/command.o: engine/texture.h engine/bih.h engine/model.h
engine/console.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/console.o: shared/ents.h shared/command.h shared/glexts.h
engine/console.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/console.o: engine/world.h engine/octa.h engine/light.h
engine/console.o: engine/texture.h engine/bih.h engine/model.h
renderer/lighting/dynlights.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
renderer/lighting/dynlights.o: shared/ents.h shared/command.h shared/glexts.h
renderer/lighting/dynlights.o: shared/glemu.h shared/iengine.h shared/igame.h
renderer/lighting/dynlights.o: engine/world.h engine/octa.h engine/light.h
renderer/lighting/dynlights.o: engine/texture.h engine/bih.h engine/model.h
engine/grass.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/grass.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/grass.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/grass.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/godrays.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/godrays.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/godrays.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/godrays.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/light.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/light.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/light.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/light.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/main.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/main.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/main.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/main.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/material.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/material.o: shared/ents.h shared/command.h shared/glexts.h
engine/material.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/material.o: engine/world.h engine/octa.h engine/light.h
engine/material.o: engine/texture.h engine/bih.h engine/model.h
engine/menus.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/menus.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/menus.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/menus.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/movie.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/movie.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/movie.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/movie.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/normal.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/normal.o: shared/ents.h shared/command.h shared/glexts.h
engine/normal.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/normal.o: engine/world.h engine/octa.h engine/light.h engine/texture.h
engine/normal.o: engine/bih.h engine/model.h
engine/octa.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/octa.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/octa.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/octa.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/octaedit.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/octaedit.o: shared/ents.h shared/command.h shared/glexts.h
engine/octaedit.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/octaedit.o: engine/world.h engine/octa.h engine/light.h
engine/octaedit.o: engine/texture.h engine/bih.h engine/model.h
engine/octarender.o: engine/engine.h shared/cube.h shared/tools.h
engine/octarender.o: shared/geom.h shared/ents.h shared/command.h
engine/octarender.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/octarender.o: shared/igame.h engine/world.h engine/octa.h
engine/octarender.o: engine/light.h engine/texture.h engine/bih.h
engine/octarender.o: engine/model.h
engine/physics.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/physics.o: shared/ents.h shared/command.h shared/glexts.h
engine/physics.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/physics.o: engine/world.h engine/octa.h engine/light.h
engine/physics.o: engine/texture.h engine/bih.h engine/model.h engine/mpr.h
engine/pvs.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/pvs.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/pvs.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/pvs.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/rendergl.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/rendergl.o: shared/ents.h shared/command.h shared/glexts.h
engine/rendergl.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/rendergl.o: engine/world.h engine/octa.h engine/light.h
engine/rendergl.o: engine/texture.h engine/bih.h engine/model.h
renderer/renderlights.o: engine/engine.h shared/cube.h shared/tools.h
renderer/renderlights.o: shared/geom.h shared/ents.h shared/command.h
renderer/renderlights.o: shared/glexts.h shared/glemu.h shared/iengine.h
renderer/renderlights.o: shared/igame.h engine/world.h engine/octa.h
renderer/renderlights.o: engine/light.h engine/texture.h engine/bih.h
renderer/renderlights.o: engine/model.h
engine/rendermodel.o: engine/engine.h shared/cube.h shared/tools.h
engine/rendermodel.o: shared/geom.h shared/ents.h shared/command.h
engine/rendermodel.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/rendermodel.o: shared/igame.h engine/world.h engine/octa.h
engine/rendermodel.o: engine/light.h engine/texture.h engine/bih.h
engine/rendermodel.o: engine/model.h engine/ragdoll.h engine/animmodel.h
engine/rendermodel.o: engine/vertmodel.h engine/skelmodel.h engine/hitzone.h
engine/rendermodel.o: engine/md2.h engine/md3.h engine/md5.h engine/obj.h
engine/rendermodel.o: engine/smd.h engine/iqm.h
engine/renderparticles.o: engine/engine.h shared/cube.h shared/tools.h
engine/renderparticles.o: shared/geom.h shared/ents.h shared/command.h
engine/renderparticles.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/renderparticles.o: shared/igame.h engine/world.h engine/octa.h
engine/renderparticles.o: engine/light.h engine/texture.h engine/bih.h
engine/renderparticles.o: engine/model.h engine/particlerenderer.h renderer/impactfx.h engine/explosion.h
engine/renderparticles.o: engine/lensflare.h engine/lightning.h
engine/rendersky.o: engine/engine.h shared/cube.h shared/tools.h
engine/rendersky.o: shared/geom.h shared/ents.h shared/command.h
engine/rendersky.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/rendersky.o: shared/igame.h engine/world.h engine/octa.h
engine/rendersky.o: engine/light.h engine/texture.h engine/bih.h
engine/rendersky.o: engine/model.h
engine/rendertext.o: engine/engine.h shared/cube.h shared/tools.h
engine/rendertext.o: shared/geom.h shared/ents.h shared/command.h
engine/rendertext.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/rendertext.o: shared/igame.h engine/world.h engine/octa.h
engine/rendertext.o: engine/light.h engine/texture.h engine/bih.h
engine/rendertext.o: engine/model.h
renderer/renderva.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
renderer/renderva.o: shared/ents.h shared/command.h shared/glexts.h
renderer/renderva.o: shared/glemu.h shared/iengine.h shared/igame.h
renderer/renderva.o: engine/world.h engine/octa.h engine/light.h
renderer/renderva.o: engine/texture.h engine/bih.h engine/model.h
engine/server.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/server.o: shared/ents.h shared/command.h shared/glexts.h
engine/server.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/server.o: engine/world.h engine/octa.h engine/light.h engine/texture.h
engine/server.o: engine/bih.h engine/model.h
engine/serverbrowser.o: engine/engine.h shared/cube.h shared/tools.h
engine/serverbrowser.o: shared/geom.h shared/ents.h shared/command.h
engine/serverbrowser.o: shared/glexts.h shared/glemu.h shared/iengine.h
engine/serverbrowser.o: shared/igame.h engine/world.h engine/octa.h
engine/serverbrowser.o: engine/light.h engine/texture.h engine/bih.h
engine/serverbrowser.o: engine/model.h
engine/shader.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/shader.o: shared/ents.h shared/command.h shared/glexts.h
engine/shader.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/shader.o: engine/world.h engine/octa.h engine/light.h engine/texture.h
engine/shader.o: engine/bih.h engine/model.h
engine/acoustics.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/acoustics.o: shared/ents.h shared/command.h shared/glexts.h
engine/acoustics.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/acoustics.o: engine/world.h engine/octa.h engine/light.h
engine/acoustics.o: engine/texture.h engine/bih.h engine/model.h
engine/acoustics.o: engine/acoustics.h
engine/sound.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/sound.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/sound.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/sound.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/sound.o: engine/acoustics.h
engine/stain.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/stain.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/stain.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/stain.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/texture.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/texture.o: shared/ents.h shared/command.h shared/glexts.h
engine/texture.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/texture.o: engine/world.h engine/octa.h engine/light.h
engine/texture.o: engine/texture.h engine/bih.h engine/model.h
engine/ui.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/ui.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/ui.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/ui.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/ui.o: engine/textedit.h
engine/water.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/water.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/water.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/water.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/world.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/world.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
engine/world.o: shared/iengine.h shared/igame.h engine/world.h engine/octa.h
engine/world.o: engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/worldio.o: engine/engine.h shared/cube.h shared/tools.h shared/geom.h
engine/worldio.o: shared/ents.h shared/command.h shared/glexts.h
engine/worldio.o: shared/glemu.h shared/iengine.h shared/igame.h
engine/worldio.o: engine/world.h engine/octa.h engine/light.h
engine/worldio.o: engine/texture.h engine/bih.h engine/model.h
engine/worldio.o: renderer/lighting/baking/lightmap.h
game/ai.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/ai.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/ai.o: shared/iengine.h shared/igame.h game/ai.h
game/client.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/client.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/client.o: shared/iengine.h shared/igame.h game/ai.h game/ctf.h
game/entities.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/entities.o: shared/ents.h shared/command.h shared/glexts.h
game/entities.o: shared/glemu.h shared/iengine.h shared/igame.h game/ai.h
game/game.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/game.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/game.o: shared/iengine.h shared/igame.h game/ai.h
game/game.o: game/monster.h
game/render.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/render.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/render.o: shared/iengine.h shared/igame.h game/ai.h
game/render.o: game/monster.h
game/scoreboard.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/scoreboard.o: shared/ents.h shared/command.h shared/glexts.h
game/scoreboard.o: shared/glemu.h shared/iengine.h shared/igame.h game/ai.h
game/server.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/server.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/server.o: shared/iengine.h shared/igame.h game/ai.h game/ctf.h
game/server.o: game/extinfo.h game/aiman.h
game/monster.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/monster.o: shared/ents.h shared/command.h shared/glexts.h
game/monster.o: shared/glemu.h shared/iengine.h shared/igame.h game/ai.h
game/monster.o: game/monster.h
game/movable.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/movable.o: shared/ents.h shared/command.h shared/glexts.h
game/movable.o: shared/glemu.h shared/iengine.h shared/igame.h
game/movable.o: game/ai.h
game/waypoint.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/waypoint.o: shared/ents.h shared/command.h shared/glexts.h
game/waypoint.o: shared/glemu.h shared/iengine.h shared/igame.h game/ai.h
game/weapon.o: game/game.h shared/cube.h shared/tools.h shared/geom.h
game/weapon.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h
game/weapon.o: shared/iengine.h shared/igame.h game/ai.h
game/weapon.o: game/monster.h
game/weapon.o: renderer/impactfx.h
renderer/impactfx.o: renderer/impactfx.h engine/particlerenderer.h engine/engine.h shared/cube.h shared/tools.h shared/geom.h
renderer/impactfx.o: shared/ents.h shared/command.h shared/glexts.h shared/glemu.h shared/iengine.h shared/igame.h
renderer/impactfx.o: engine/world.h engine/octa.h engine/light.h engine/texture.h engine/bih.h engine/model.h
engine/main.o engine/rendergl.o renderer/renderlights.o engine/renderparticles.o engine/shader.o engine/world.o engine/worldio.o \
engine/aa.o engine/clouds.o engine/grass.o engine/lensflare.o engine/rendergl.o renderer/renderlights.o renderer/renderva.o \
engine/shader.o engine/stain.o engine/water.o renderer/bloom.o renderer/cortao.o renderer/hmm.o renderer/profiler.o \
renderer/tonemap.o renderer/volumetrics.o $(filter renderer/particles/% renderer/raytracing/%,$(CLIENT_OBJS)): \
    renderer/profiler.h

renderer/volumetrics.o $(filter renderer/particles/%,$(CLIENT_OBJS)): renderer/particles/particles.h
engine/main.o engine/octarender.o engine/world.o engine/rendergl.o engine/rendermodel.o \
$(filter renderer/raytracing/% renderer/particles/%,$(CLIENT_OBJS)): renderer/raytracing/raytracing.h
engine/main.o engine/rendergl.o renderer/renderlights.o engine/shader.o engine/world.o renderer/lighting/dynlights.o \
renderer/lighting/lighting.o renderer/lighting/lights.o renderer/lighting/direct.o renderer/lighting/sampling.o \
renderer/raytracing/visibility.o renderer/lighting/sun.o renderer/lighting/point.o renderer/lighting/spot.o renderer/lighting/area.o: \
    renderer/lighting/lighting.h
renderer/lighting/sky.o: renderer/lighting/lighting.h renderer/profiler.h
renderer/lighting/lighting.o: renderer/hdr.h
renderer/lighting/direct.o: renderer/profiler.h renderer/raytracing/raytracing.h renderer/renderer.h renderer/lighting/gi/gi.h
engine/rendergl.o: renderer/lighting/gi/gi.h
renderer/lighting/lighting.o: renderer/lighting/gi/gi.h renderer/lighting/baking/worlddebug.h
renderer/lighting/gi/gi.o: renderer/lighting/gi/gi.h renderer/lighting/baking/worlddebug.h renderer/lighting/lighting.h renderer/profiler.h renderer/raytracing/internal.h renderer/renderer.h
renderer/lighting/baking/worlddebug.o: renderer/lighting/baking/worlddebug.h renderer/lighting/gi/gi.h engine/engine.h
renderer/lighting/baking/lightmap.o renderer/lighting/baking/lightmapuv.o renderer/lighting/baking/lightmapatlas.o renderer/lighting/baking/lightmapsurface.o renderer/lighting/baking/lightmapdebug.o: renderer/lighting/baking/lightmapinternal.h renderer/lighting/baking/lightmap.h renderer/profiler.h engine/engine.h
renderer/lighting/baking/lightmap.o: renderer/hmm.h
renderer/lighting/baking/skybake.o: renderer/lighting/baking/lightmapinternal.h renderer/lighting/baking/lightmap.h renderer/profiler.h \
	renderer/lighting/gi/gi.h renderer/lighting/lighting.h renderer/raytracing/internal.h renderer/renderer.h engine/engine.h \
	renderer/lighting/probes/probes.h
engine/octarender.o engine/rendergl.o renderer/hmm.o renderer/renderlights.o renderer/lighting/lighting.o renderer/lighting/sky.o \
    renderer/lighting/gi/gi.o: renderer/lighting/baking/lightmap.h
engine/rendergl.o renderer/renderlights.o game/render.o renderer/lighting/lighting.o renderer/lighting/sky.o renderer/lighting/gi/gi.o \
renderer/lighting/baking/lightmap.o renderer/lighting/baking/lightmapdebug.o renderer/lighting/probes/probes.o: renderer/lighting/probes/probes.h
renderer/lighting/probes/probes.o: renderer/lighting/baking/lightmapinternal.h renderer/lighting/baking/lightmap.h \
    renderer/lighting/lighting.h renderer/lighting/gi/gi.h renderer/raytracing/internal.h renderer/profiler.h renderer/renderer.h engine/engine.h
renderer/lighting/temporal.o: renderer/lighting/lighting.h renderer/profiler.h renderer/renderer.h
engine/rendersky.o game/client.o game/entities.o game/game.o renderer/raytracing/raytracing.o: renderer/lighting/lighting.h
renderer/lighting/sampling.o renderer/raytracing/visibility.o: renderer/raytracing/raytracing.h
renderer/lighting/lights.o: renderer/profiler.h renderer/skylight.h
$(filter renderer/raytracing/%,$(CLIENT_OBJS)): renderer/raytracing/internal.h
renderer/raytracing/bvh.o: $(wildcard ../tinybvh/tiny_bvh*.h thirdparty/tinybvh/tiny_bvh*.h)
ifeq ($(PLATFORM),LINUX)
renderer/raytracing/bvh.o: CXXFLAGS += -pthread
endif
renderer/raytracing/scene.o: renderer/hmm.h
renderer/raytracing/materials.o: renderer/renderer.h
renderer/raytracing/benchmark.o: renderer/profiler.h

engine/clouds.o engine/lensflare.o engine/material.o renderer/renderlights.o engine/rendermodel.o engine/rendersky.o renderer/renderva.o \
engine/stain.o engine/world.o renderer/lighting/deferred.o renderer/lighting/dynlights.o renderer/lighting/lightculling.o \
renderer/lighting/lights.o renderer/lighting/sky.o renderer/lighting/sun.o renderer/lighting/baking/skybake.o renderer/lighting/gi/gi.o \
renderer/particles.o renderer/particles/lighting.o renderer/shadows/shadows.o renderer/skylight.o renderer/volumetrics.o: renderer/lighting/lights.h
renderer/lighting/deferred.o renderer/lighting/lightculling.o renderer/shadows/shadows.o renderer/shadows/shadowgeometry.o: \
    renderer/lighting/lighttypes.h renderer/shadows/shadowresources.h renderer/hmm.h
renderer/lighting/deferred.o renderer/lighting/lightculling.o renderer/shadows/shadows.o: renderer/lighting/lightprofile.h
renderer/lighting/deferred.o renderer/shadows/shadows.o: renderer/shadows/sampling.h
renderer/shadows/shadows.o: renderer/lighting/probes/probes.h renderer/lighting/lighting.h renderer/particles/particles.h \
    renderer/profiler.h renderer/skylight.h
renderer/renderva.o renderer/shadows/shadowgeometry.o: engine/varender.h renderer/hmm.h renderer/lighting/lights.h
renderer/shadows/shadowgeometry.o: renderer/lighting/lighting.h
renderer/renderlights.o renderer/renderer.o renderer/lighting/deferred.o renderer/lighting/lightculling.o \
renderer/lighting/sun.o renderer/shadows/shadows.o: renderer/lighting/deferred.h
renderer/lighting/deferred.o: renderer/profiler.h renderer/cortao.h renderer/particles/particles.h renderer/raytracing/raytracing.h \
    renderer/renderer.h renderer/skylight.h renderer/volumetrics.h renderer/lighting/lighting.h
renderer/lighting/lightculling.o: renderer/particles/particles.h renderer/lighting/lighting.h
renderer/renderer.o: renderer/hdr.h renderer/renderer.h renderer/volumetrics.h renderer/profiler.h renderer/raytracing/raytracing.h \
    renderer/lighting/lighting.h renderer/lighting/lights.h renderer/particles/particles.h
engine/main.o engine/octarender.o engine/rendergl.o engine/shader.o engine/world.o renderer/raytracing/reflections.o: renderer/renderer.h
engine/rendermodel.o renderer/shadows/shadowgeometry.o: renderer/modelbatches.h renderer/raytracing/raytracing.h
engine/grass.o engine/octaedit.o engine/octarender.o engine/rendergl.o engine/rendermodel.o engine/rendersky.o engine/world.o \
renderer/hmm.o renderer/renderlights.o renderer/renderva.o renderer/renderer.o renderer/volumetrics.o \
renderer/lighting/deferred.o renderer/lighting/lightculling.o renderer/lighting/sun.o \
renderer/shadows/shadowgeometry.o renderer/shadows/shadows.o: renderer/shadows/shadows.h
renderer/raytracing/reflections.o: renderer/lighting/deferred.h
renderer/cortao.o renderer/renderlights.o: renderer/cortao.h

shared/cube.h.gch: shared/tools.h shared/geom.h shared/ents.h
shared/cube.h.gch: shared/command.h shared/glexts.h shared/glemu.h
shared/cube.h.gch: shared/iengine.h shared/igame.h
engine/engine.h.gch: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
engine/engine.h.gch: shared/command.h shared/glexts.h shared/glemu.h
engine/engine.h.gch: shared/iengine.h shared/igame.h engine/world.h
engine/engine.h.gch: engine/octa.h engine/light.h engine/texture.h
engine/engine.h.gch: engine/bih.h engine/model.h
game/game.h.gch: shared/cube.h shared/tools.h shared/geom.h shared/ents.h
game/game.h.gch: shared/command.h shared/glexts.h shared/glemu.h
game/game.h.gch: shared/iengine.h shared/igame.h game/ai.h game/monster.h

standalone/shared/crypto.o: shared/cube.h shared/tools.h shared/geom.h
standalone/shared/crypto.o: shared/ents.h shared/command.h shared/iengine.h
standalone/shared/crypto.o: shared/igame.h
standalone/shared/stream.o: shared/cube.h shared/tools.h shared/geom.h
standalone/shared/stream.o: shared/ents.h shared/command.h shared/iengine.h
standalone/shared/stream.o: shared/igame.h
standalone/shared/tools.o: shared/cube.h shared/tools.h shared/geom.h
standalone/shared/tools.o: shared/ents.h shared/command.h shared/iengine.h
standalone/shared/tools.o: shared/igame.h
standalone/engine/command.o: engine/engine.h shared/cube.h shared/tools.h
standalone/engine/command.o: shared/geom.h shared/ents.h shared/command.h
standalone/engine/command.o: shared/iengine.h shared/igame.h engine/world.h
standalone/engine/server.o: engine/engine.h shared/cube.h shared/tools.h
standalone/engine/server.o: shared/geom.h shared/ents.h shared/command.h
standalone/engine/server.o: shared/iengine.h shared/igame.h engine/world.h
standalone/engine/worldio.o: engine/engine.h shared/cube.h shared/tools.h
standalone/engine/worldio.o: shared/geom.h shared/ents.h shared/command.h
standalone/engine/worldio.o: shared/iengine.h shared/igame.h engine/world.h
standalone/game/entities.o: game/game.h shared/cube.h shared/tools.h
standalone/game/entities.o: shared/geom.h shared/ents.h shared/command.h
standalone/game/entities.o: shared/iengine.h shared/igame.h game/ai.h
standalone/game/server.o: game/game.h shared/cube.h shared/tools.h
standalone/game/server.o: shared/geom.h shared/ents.h shared/command.h
standalone/game/server.o: shared/iengine.h shared/igame.h game/ai.h
standalone/game/server.o: game/ctf.h game/extinfo.h game/aiman.h
standalone/engine/master.o: shared/cube.h shared/tools.h shared/geom.h
standalone/engine/master.o: shared/ents.h shared/command.h shared/iengine.h
standalone/engine/master.o: shared/igame.h

standalone/shared/cube.h.gch: shared/tools.h shared/geom.h shared/ents.h
standalone/shared/cube.h.gch: shared/command.h shared/iengine.h
standalone/shared/cube.h.gch: shared/igame.h
standalone/engine/engine.h.gch: shared/cube.h shared/tools.h shared/geom.h
standalone/engine/engine.h.gch: shared/ents.h shared/command.h
standalone/engine/engine.h.gch: shared/iengine.h shared/igame.h
standalone/engine/engine.h.gch: engine/world.h
standalone/game/game.h.gch: shared/cube.h shared/tools.h shared/geom.h
standalone/game/game.h.gch: shared/ents.h shared/command.h shared/iengine.h
standalone/game/game.h.gch: shared/igame.h game/ai.h game/monster.h

# Named-property light sidecar codec.
engine/world.o: engine/lightfile.h

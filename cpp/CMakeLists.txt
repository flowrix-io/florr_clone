cmake_minimum_required(VERSION 3.16)
project(flowrix_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# --- build flavours ----------------------------------------------------------
# Two, chosen with -DFLIX_BUILD=dev or -DFLIX_BUILD=release:
#
#   dev      what you build while working on the game. Still optimised: the
#            native client rasterises every pixel on the CPU, and an -O0 build
#            does not reach a frame rate you can judge anything by. The web
#            client always emits browser Canvas2D operations instead. Frame
#            pointers are kept so a profile has call stacks.
#   release  what ships. -O3, no debug info, asserts and the web build's
#            runtime checks compiled out.
#
# The flavour is the knob; CMAKE_BUILD_TYPE follows from it rather than being
# set alongside it, so there is only one way to say which build this is.
set(FLIX_BUILD "dev" CACHE STRING "Build flavour: dev or release")
set_property(CACHE FLIX_BUILD PROPERTY STRINGS dev release)

if(FLIX_BUILD STREQUAL "release")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Follows FLIX_BUILD" FORCE)
elseif(FLIX_BUILD STREQUAL "dev")
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Follows FLIX_BUILD" FORCE)
  # RelWithDebInfo defines NDEBUG, which compiles out every assert -- the one
  # thing a development build is most for. Take it back off the flags.
  string(REPLACE "-DNDEBUG" "" CMAKE_CXX_FLAGS_RELWITHDEBINFO
                 "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
  add_compile_options(-fno-omit-frame-pointer)
  # What a development build compiles differently. Today that is two things:
  # the account abuse limits are not enforced (server/account_limits.h), and
  # the web client does not guard against scripted input (client/main.cpp,
  # third_party/cpp_canvas/input_guard.h). It is a compile definition rather
  # than a runtime flag so that a release build cannot be talked into turning
  # them off.
  add_compile_definitions(FLIX_DEV_BUILD)
else()
  message(FATAL_ERROR "FLIX_BUILD must be dev or release, not '${FLIX_BUILD}'")
endif()
message(STATUS "flowrix: ${FLIX_BUILD} build (${CMAKE_BUILD_TYPE})")

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# --- what the web build is ---------------------------------------------------
# `emcmake cmake ..` sets EMSCRIPTEN and builds THREE targets: the client, as a
# page; the server, as a Node program; and the offline build, which is both of
# them in one page. A browser tab cannot listen on a port, but Node can, so the
# server's web build targets Node rather than the page -- see its link step
# below. The offline build's server listens on nothing: its client is in the
# same page and reaches it over an in-page loopback (shared/net/web_channel.h),
# and the whole game ships as one HTML file that opens from disk. The tools and
# the test binary are the only native-only targets.
#
# FLIX_WEB_BUILD is what the client compiles differently: the chat tags that
# need a document to mean anything are honoured only where there is one. See
# shared/game/markup.h.
if(NOT EMSCRIPTEN)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
endif()

# --- what the web client draws with ------------------------------------------
# The browser build's Canvas has two backends, chosen with -DFLIX_RENDERER:
#
#   canvas2d  the page's own Canvas2D, fed a batched op stream
#             (third_party/cpp_canvas/canvas.cpp). The default, and what ships.
#   skia      Skia's GPU renderer in a WebGL context on the page's canvas
#             (third_party/cpp_canvas/canvas_skia.cpp), linked from a prebuilt
#             static Skia for wasm32-emscripten; see FLIX_SKIA_DIR below.
#
# The client code is the same either way: both are the one Canvas API. A
# native build always draws with the software rasterizer, and the prebuilt
# Skia is wasm only, so asking a native build for Skia is an error.
set(FLIX_RENDERER "canvas2d" CACHE STRING "Web client renderer: canvas2d or skia")
set_property(CACHE FLIX_RENDERER PROPERTY STRINGS canvas2d skia)
if(NOT FLIX_RENDERER STREQUAL "canvas2d" AND NOT FLIX_RENDERER STREQUAL "skia")
  message(FATAL_ERROR "FLIX_RENDERER must be canvas2d or skia, not '${FLIX_RENDERER}'")
endif()
if(FLIX_RENDERER STREQUAL "skia" AND NOT EMSCRIPTEN)
  message(FATAL_ERROR "FLIX_RENDERER=skia is for the web build: configure with emcmake")
endif()
message(STATUS "flowrix: web renderer ${FLIX_RENDERER}")

if(FLIX_RENDERER STREQUAL "skia")
  # The libraries: rust-skia's prebuilt binaries for wasm32-unknown-emscripten,
  # release 0.153.3 (Skia m153; features gl, svg, textlayout, webp, pdf; built
  # with emscripten 4.0.6, -msimd128 and wasm longjmp), unpacked as they come.
  # They are not part of the repository. cpp_canvas links them and fetches the
  # matching headers into its own build tree (see its CMakeLists.txt).
  set(FLIX_SKIA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../skia-wasm" CACHE PATH
      "Directory holding the prebuilt Skia static libraries for wasm")
  if(NOT EXISTS "${FLIX_SKIA_DIR}/libskia.wasm.a")
    message(FATAL_ERROR
      "FLIX_RENDERER=skia needs the prebuilt Skia: no libskia.wasm.a in ${FLIX_SKIA_DIR}. "
      "Point -DFLIX_SKIA_DIR at the unpacked rust-skia wasm32-unknown-emscripten binaries.")
  endif()

  # The prebuilt's setjmp/longjmp is wasm's own, which emscripten will not
  # link beside its JavaScript exception throwing -- so nothing in this build
  # may throw, and everything is compiled with -fno-exceptions. That changes
  # nothing a program could see: an emscripten build never catches (exception
  # catching is off by default), so a throw has always ended the program, and
  # under -fno-exceptions the same failure aborts it instead. The whole build
  # rather than the client's half, because the offline page links the server
  # into the same wasm.
  add_compile_options(-fno-exceptions)
  add_link_options(-fno-exceptions)
endif()

# --- cpp_canvas: the Canvas2D-alike renderer ---------------------------------
# A git submodule (https://github.com/sussybite8888/cpp_canvas), built through
# its own CMakeLists.txt as the static library `cpp_canvas`: canvas.cpp (or
# canvas_skia.cpp with CPP_CANVAS_SKIA), font.cpp, svg.cpp, window.cpp and
# touch_gesture.cpp. Natively it links SDL2 and Threads itself; the web build
# links neither. Its demo and its own tests are not built here.
set(FLIX_CANVAS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp_canvas)
if(NOT EXISTS "${FLIX_CANVAS_DIR}/CMakeLists.txt")
  # A clone made without --recursive has the directory but not its contents.
  find_package(Git QUIET)
  if(GIT_FOUND)
    message(STATUS "flowrix: fetching the cpp_canvas submodule")
    execute_process(COMMAND ${GIT_EXECUTABLE} submodule update --init third_party/cpp_canvas
                    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  endif()
  if(NOT EXISTS "${FLIX_CANVAS_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "cpp/third_party/cpp_canvas is empty: run `git submodule update --init`")
  endif()
endif()
set(CPP_CANVAS_BUILD_DEMO OFF)
set(CPP_CANVAS_BUILD_TESTS OFF)
if(FLIX_RENDERER STREQUAL "skia")
  set(CPP_CANVAS_SKIA ON)
  # A cache entry, not a plain variable: the subproject declares it with
  # set(CACHE), which under its policy version drops a plain one.
  set(CPP_CANVAS_SKIA_DIR "${FLIX_SKIA_DIR}" CACHE PATH "Follows FLIX_SKIA_DIR" FORCE)
else()
  set(CPP_CANVAS_SKIA OFF)
endif()
add_subdirectory(third_party/cpp_canvas)
target_compile_options(cpp_canvas PRIVATE -w)   # third-party: not ours to lint

# --- shared: engine core linked by both binaries -----------------------------
add_library(flix_shared STATIC
  shared/ecs/world.cpp
  shared/core/json.cpp
  shared/core/process_stats.cpp
  shared/net/transport.cpp
  shared/net/web_channel.cpp
  shared/net/websocket.cpp
  shared/net/admin_db.cpp
  shared/net/admin_dashboard.cpp
  shared/game/rarity.cpp
  shared/game/config.cpp
  shared/game/stats.cpp
  shared/game/creation.cpp
  shared/game/creation_json.cpp
  shared/game/skin_format.cpp
  shared/game/skin_likeness.cpp
  shared/game/map_elements.cpp
  shared/game/terrain.cpp
  shared/game/tiled_map.cpp
  shared/game/admin_arena.cpp
  shared/game/worldgen.cpp
  shared/game/generated_map.cpp
  shared/game/discovery.cpp
  shared/game/spatial.cpp
  shared/game/waves.cpp
  shared/game/chat_images.cpp
  shared/game/html_entities.cpp
  shared/game/markup.cpp
)
target_include_directories(flix_shared PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# --- server ------------------------------------------------------------------
add_library(flix_server STATIC
  server/game_server.cpp
  server/accounts.cpp
  server/achievements.cpp
  server/admin_cursor.cpp
  server/chat.cpp
  server/connections.cpp
  server/crafting.cpp
  server/custom_mode.cpp
  server/friends.cpp
  server/guild_service.cpp
  server/inventory.cpp
  server/leaderboard.cpp
  server/loadout.cpp
  server/notifications.cpp
  server/players.cpp
  server/profile.cpp
  server/profile_view.cpp
  server/realms.cpp
  server/restart.cpp
  server/loot_eligibility.cpp
  server/rewards.cpp
  server/shop.cpp
  server/skins.cpp
  server/squad_service.cpp
  server/talents.cpp
  server/account_limits.cpp
  server/account_search.cpp
  server/admin_dashboard.cpp
  server/admin_db.cpp
  server/admin_db_key.cpp
  server/admin_log.cpp
  server/admin_history.cpp
  server/bot_ai.cpp
  server/auto_update.cpp
  server/admin_arena.cpp
  server/event_setup.cpp
  server/farming_boost.cpp
  server/hosted_kits.cpp
  server/admin_tools.cpp
  server/polls.cpp
  server/market.cpp
  server/chat_commands.cpp
  server/commands/admin_accounts.cpp
  server/commands/admin_command.cpp
  server/commands/admin_events.cpp
  server/commands/admin_guilds.cpp
  server/commands/admin_inventory.cpp
  server/commands/admin_maintenance.cpp
  server/commands/admin_moderation.cpp
  server/commands/admin_permissions.cpp
  server/commands/admin_players.cpp
  server/commands/admin_population.cpp
  server/commands/admin_rewards.cpp
  server/commands/admin_spawning.cpp
  server/commands/arguments.cpp
  server/commands/channels.cpp
  server/commands/guilds.cpp
  server/commands/help.cpp
  server/commands/info.cpp
  server/commands/moderation.cpp
  server/commands/squads.cpp
  server/checkpoints.cpp
  server/discovery.cpp
  server/chat_moderation.cpp
  server/replication.cpp
  server/session.cpp
  server/sacrifice.cpp
  server/sacrifice_runner.cpp
  server/universal_participation.cpp
  server/universal_spawn.cpp
  server/universal_phases.cpp
  server/hel_petals.cpp
  server/disguise.cpp
  server/splitter.cpp
  server/squads.cpp
  server/waves.cpp
  server/cluster/copy.cpp
  server/cluster/gateway.cpp
  server/cluster/host.cpp
  server/cluster/lease_journal.cpp
  server/cluster/link.cpp
  server/cluster/linking.cpp
  server/cluster/membership.cpp
  server/cluster/placement.cpp
  server/cluster/replication_codec.cpp
  server/cluster/row_merge.cpp
  server/cluster/shard.cpp
  server/trials.cpp
  server/db.cpp
  server/crypto.cpp
  server/systems/movement.cpp
  server/systems/mob_ai.cpp
  server/systems/petals.cpp
  server/systems/combat.cpp
  server/systems/spawning.cpp
  server/systems/mode_spawning.cpp
  server/systems/loot.cpp
  server/systems/npcs.cpp
  server/systems/dungeons.cpp
)
target_link_libraries(flix_server PUBLIC flix_shared)
if(EMSCRIPTEN)
  set_source_files_properties(server/cluster/replication_codec.cpp PROPERTIES COMPILE_OPTIONS "-sUSE_ZLIB=1")
  target_link_options(flix_server INTERFACE "-sUSE_ZLIB=1")
else()
  find_package(ZLIB 1.2.9 REQUIRED) # uncompress2 checks the exact input length
  target_link_libraries(flix_server PRIVATE ZLIB::ZLIB)
endif()

add_executable(flowrix_server server/main.cpp)
target_link_libraries(flowrix_server PRIVATE flix_server)

# --- client ------------------------------------------------------------------
add_library(flix_client STATIC
  client/app.cpp
  client/app_frame.cpp
  client/app_login.cpp
  client/app_lobby.cpp
  client/app_game.cpp
  client/app_hud.cpp
  client/app_minimap.cpp
  client/app_world_map.cpp
  client/app_chat.cpp
  client/app_boss_leaderboards.cpp
  client/chat_bubbles.cpp
  client/chat_format.cpp
  client/console_log.cpp
  client/boost_view.cpp
  client/inventory.cpp
  client/net_client.cpp
  client/net_admin.cpp
  client/net_inventory.cpp
  client/net_profile.cpp
  client/net_skins.cpp
  client/net_social.cpp
  client/net_world.cpp
  client/world_view.cpp
  client/ui/draw.cpp
  client/ui/name_style.cpp
  client/ui/text.cpp
  client/ui/face_metrics.cpp
  client/ui/text_cache.cpp
  client/ui/text_atlas.cpp
  client/ui/text_input.cpp
  client/ui/text_select.cpp
  client/ui/context_menu.cpp
  client/ui/remote_image.cpp
  client/ui/menu_style.cpp
  client/ui/menu_widgets.cpp
  client/ui/item_tile.cpp
  client/ui/petal_hover.cpp
  client/ui/menus.cpp
  client/ui/menu_inventory.cpp
  client/ui/menu_slot_card.cpp
  client/ui/store_window.cpp
  client/ui/menu_absorb.cpp
  client/ui/menu_crafting.cpp
  client/ui/menu_oracle.cpp
  client/ui/menu_trade.cpp
  client/ui/menu_assembler.cpp
  client/ui/menu_kill_coins.cpp
  client/ui/menu_titan.cpp
  client/ui/menu_gallery.cpp
  client/ui/menu_friends.cpp
  client/ui/menu_guild.cpp
  client/ui/menu_admin_dashboard.cpp
  client/ui/menu_admin_tools.cpp
  client/ui/menu_poll.cpp
  client/ui/menu_admin_history.cpp
    client/ui/menu_market.cpp
  client/ui/menu_admin_db.cpp
  client/ui/menu_assets.cpp
  client/ui/asset_files.cpp
  client/ui/code_editor.cpp
  client/ui/menu_talents.cpp
  client/ui/menu_shop.cpp
  client/ui/menu_skins.cpp
  client/ui/skin_draft.cpp
  client/ui/menu_leaderboard.cpp
  client/ui/menu_achievements.cpp
  client/ui/menu_player_profile.cpp
  client/ui/menu_notifications.cpp
  client/ui/menu_account.cpp
  client/ui/menu_changelog.cpp
  client/ui/menu_settings.cpp
  client/ui/mobile_controls.cpp
  client/ui/touch_scroll.cpp
  client/ui/star_shower.cpp
  client/ui/tutorial.cpp
  client/render/art_cache.cpp
  client/render/darkness.cpp
  client/render/mob_art.cpp
  client/render/skin_render.cpp
  client/render/sprites.cpp
  client/render/world_renderer.cpp
  client/render/world_renderer_effects.cpp
  client/render/world_renderer_events.cpp
  client/render/world_renderer_flowers.cpp
  client/render/world_renderer_glitch.cpp
  client/render/world_renderer_ground.cpp
  client/render/world_renderer_map_elements.cpp
  client/render/world_renderer_mobs.cpp
  client/render/world_renderer_overlays.cpp
  client/render/world_renderer_petals.cpp
  client/render/world_renderer_terrain.cpp
  client/web/boot.cpp
  client/web/reload.cpp
)
target_link_libraries(flix_client PUBLIC flix_shared cpp_canvas)

add_executable(flowrix_client client/main.cpp)
target_link_libraries(flowrix_client PRIVATE flix_client)

# Browser-only: the settings and session files are the client's whole writable
# state, and MEMFS does not survive a reload. See client/web/persist.cpp.
if(EMSCRIPTEN)
  target_sources(flix_client PRIVATE client/web/persist.cpp)
endif()

# --- runtime data ------------------------------------------------------------
# The browser build loads this exact face from Google Fonts. Stage a pinned
# copy for the native client so its typography does not depend on whatever
# sans-serif happens to be installed on the host OS. Bold only, like gardn:
# every label in the client is set in it.
set(FLIX_DATA_DIR ${CMAKE_CURRENT_BINARY_DIR}/data)
file(MAKE_DIRECTORY ${FLIX_DATA_DIR})
set(FLIX_GOOGLE_FONTS_REV ade3d1533e06b2b1462ffcde8e08b129627ca360)
set(FLIX_GOOGLE_FONTS_ROOT
    "https://raw.githubusercontent.com/google/fonts/${FLIX_GOOGLE_FONTS_REV}/ufl/ubuntu")

function(flix_stage_font filename sha256)
  set(destination "${FLIX_DATA_DIR}/${filename}")
  if(EXISTS "${destination}")
    file(SHA256 "${destination}" existing_hash)
    if(existing_hash STREQUAL sha256)
      return()
    endif()
  endif()
  file(DOWNLOAD "${FLIX_GOOGLE_FONTS_ROOT}/${filename}" "${destination}"
       EXPECTED_HASH "SHA256=${sha256}" TLS_VERIFY ON STATUS download_status)
  list(GET download_status 0 download_code)
  list(GET download_status 1 download_message)
  if(NOT download_code EQUAL 0)
    message(FATAL_ERROR "Could not stage ${filename}: ${download_message}")
  endif()
endfunction()

flix_stage_font(Ubuntu-Bold.ttf
               679b5c1e09cab3156bb8ef529735f9382bf31ca7ac737382ab959297f8d82ad4)

# What every run measures -- each character's advance and the em box -- is
# fixed by that file, so the build works it out once and compiles it into the
# client (client/ui/face_metrics.h) instead of the client reading
# the face at run time or asking the browser. tools/font_table.cpp writes the
# table, through the same Font reader the native client loads the file with.
# It is a build step, not a configure one, so the table cannot outlive the
# face it was made from: natively the tool runs as it is, and on the web it is
# compiled for, and run under, the Node the emscripten toolchain found (CMake
# puts CMAKE_CROSSCOMPILING_EMULATOR in front of a target it runs).
#
# The web client never draws with the face either -- the browser sets every
# run in the Ubuntu the page links from Google Fonts -- so the table is all of
# it the client carries. The TTF itself is embedded only in the offline page,
# which has nowhere to fetch a face from and registers this one with the
# document, and in a Skia client (FLIX_RENDERER=skia), which sets text itself.
# See the link options under EMSCRIPTEN below.
add_executable(font_table tools/font_table.cpp)
target_link_libraries(font_table PRIVATE cpp_canvas)
target_include_directories(font_table PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(EMSCRIPTEN)
  if(NOT CMAKE_CROSSCOMPILING_EMULATOR)
    message(FATAL_ERROR "The emscripten toolchain found no Node to run tools/font_table.cpp")
  endif()
  # A command-line program: it reads and writes the host's own files.
  target_link_options(font_table PRIVATE
    "-sENVIRONMENT=node" "-sNODERAWFS=1" "-sEXIT_RUNTIME=1" "-sALLOW_MEMORY_GROWTH=1")
endif()
set(FLIX_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${FLIX_GENERATED_DIR})
set(FLIX_FACE_TABLE ${FLIX_GENERATED_DIR}/face_metrics_table.inc)
add_custom_command(
  OUTPUT ${FLIX_FACE_TABLE}
  COMMAND font_table ${FLIX_DATA_DIR}/Ubuntu-Bold.ttf ${FLIX_FACE_TABLE}
  DEPENDS font_table ${FLIX_DATA_DIR}/Ubuntu-Bold.ttf
  COMMENT "Tabulating the font's metrics"
  VERBATIM)
target_sources(flix_client PRIVATE ${FLIX_FACE_TABLE})
target_include_directories(flix_client PRIVATE ${FLIX_GENERATED_DIR})

# What stages the JSON content (see the staging command below). Built from the
# game's own JSON reader rather than linked against flix_shared, which it would
# otherwise have to wait for; json.cpp needs nothing but headers.
add_executable(json_minify tools/json_minify.cpp shared/core/json.cpp)
target_include_directories(json_minify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(EMSCRIPTEN)
  target_link_options(json_minify PRIVATE
    "-sENVIRONMENT=node" "-sNODERAWFS=1" "-sEXIT_RUNTIME=1" "-sALLOW_MEMORY_GROWTH=1")
endif()

# The repository's data/ (mobs.json, petals.json, mob_drops.json) and maps/ are
# the single source of truth; stage them beside the binaries so both programs
# find one content directory.
#
# Modelled as a custom COMMAND with real outputs rather than a custom TARGET
# that always runs, because the web link has to be able to DEPEND on the
# staged files. See FLIX_DATA_STAGED's use under EMSCRIPTEN below: the wasm
# embeds this directory at link time, and a target-level dependency only
# ORDERS the two, it does not make the linked wasm out of date when a data
# file changes. That is how an edited mobs.json could be staged correctly and
# still never reach the shipped build -- the link was skipped as up to date and
# the wasm kept the copy it was born with.
# The maps, out of maps/maps.json. That file is the authority on which maps
# exist and on the ORDER that decides which realm each one is; globbing *.tmj
# would stage a map nobody listed and leave the order to the file system.
#
# Read at configure time. An edit to an existing map is picked up by the
# staging command below, which depends on each file; a NEW entry in the
# manifest is picked up because the manifest itself is a configure
# dependency, so the next `make` re-runs cmake and stages it -- without this
# a map added to the list stays unstaged, the server refuses to start on the
# missing file, and every harness test fails on `h.ready`.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${CMAKE_CURRENT_SOURCE_DIR}/../maps/maps.json)
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/../maps/maps.json FLIX_MAP_MANIFEST)
string(REGEX MATCHALL "\"file\"[ \t]*:[ \t]*\"[^\"]+\"" FLIX_MAP_ENTRIES "${FLIX_MAP_MANIFEST}")
set(FLIX_MAP_FILES)
foreach(entry IN LISTS FLIX_MAP_ENTRIES)
  string(REGEX REPLACE "^.*:[ \t]*\"([^\"]+)\"$" "\\1" name "${entry}")
  list(APPEND FLIX_MAP_FILES ${CMAKE_CURRENT_SOURCE_DIR}/../maps/${name})
endforeach()
if(NOT FLIX_MAP_FILES)
  message(FATAL_ERROR "maps/maps.json names no maps")
endif()
message(STATUS "flowrix: staging maps ${FLIX_MAP_FILES}")

# Every tileset the manifest's maps name. A Tiled map references its external
# tilesets by a path relative to itself, so the readers resolve them beside the
# staged .tmj -- which only works if they are staged too. Read out of the maps
# at configure time rather than globbed, for the same reason the maps come out
# of the manifest: a .tsj no map names is not map data, and one a map names but
# the tree lacks should fail the build rather than the server.
set(FLIX_MAP_TILESETS)
foreach(map IN LISTS FLIX_MAP_FILES)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${map})
  file(READ ${map} FLIX_MAP_TEXT)
  string(REGEX MATCHALL "\"source\"[ \t]*:[ \t]*\"[^\"]+\"" FLIX_TILESET_REFS "${FLIX_MAP_TEXT}")
  foreach(ref IN LISTS FLIX_TILESET_REFS)
    string(REGEX REPLACE "^.*:[ \t]*\"([^\"]+)\"$" "\\1" source "${ref}")
    get_filename_component(name "${source}" NAME)
    if(name MATCHES "\\.tsj$")
      list(APPEND FLIX_MAP_TILESETS ${CMAKE_CURRENT_SOURCE_DIR}/../maps/${name})
    endif()
  endforeach()
endforeach()
if(NOT FLIX_MAP_TILESETS)
  message(FATAL_ERROR "no map in maps/maps.json names a tileset")
endif()
list(REMOVE_DUPLICATES FLIX_MAP_TILESETS)
message(STATUS "flowrix: staging tilesets ${FLIX_MAP_TILESETS}")

# The tile art: one SVG per tile of every tileset above. Globbed, unlike the
# maps, because the set is defined by the tilesets rather than by a list anyone
# maintains by hand, and a file the tileset names but the directory lacks is a
# warning in the client rather than a broken build.
file(GLOB FLIX_TILE_ART CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../maps/tiles/*.svg)

# The nine ground artworks. No longer map data -- the map's own bottom layer is
# the ground now -- but the title screen still paints its backdrop with them
# (App::titleBackground loads land.svg, desert.svg and the rest by bare name),
# so they still ship. Globbed: the backdrop picks one by name at run time and a
# missing one is a blank backdrop, not a broken build.
file(GLOB FLIX_GROUND_ART CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../maps/ground/*.svg)

# What the programs parse, which is staged minified (tools/json_minify.cpp),
# and the art, which is staged as it is.
set(FLIX_DATA_JSON
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/mobs.json
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/petals.json
    ${CMAKE_CURRENT_SOURCE_DIR}/../data/mob_drops.json
    ${CMAKE_CURRENT_SOURCE_DIR}/../maps/maps.json
    # Every map maps.json names. Read out of the manifest rather than globbed,
    # so adding a map is one edit in one file and the build fails loudly if the
    # manifest names one that is not there -- which is better than a server
    # that boots with a realm missing.
    ${FLIX_MAP_FILES}
    # The tilesets those maps name.
    ${FLIX_MAP_TILESETS})
set(FLIX_DATA_ART
    # The tile art the tilesets name, and the title screen's backdrops.
    ${FLIX_TILE_ART}
    ${FLIX_GROUND_ART})
set(FLIX_DATA_SOURCES ${FLIX_DATA_JSON} ${FLIX_DATA_ART})

set(FLIX_DATA_STAGED)
foreach(source IN LISTS FLIX_DATA_SOURCES)
  get_filename_component(name "${source}" NAME)
  list(APPEND FLIX_DATA_STAGED ${FLIX_DATA_DIR}/${name})
endforeach()

# Everything the directory is allowed to contain, as bare names: the files
# staged below, plus the font, which is downloaded into it at configure
# time instead.
# Written out for the prune script -- through a file rather than a command line
# because the list is a few hundred names long.
#
# Rewritten only when it changes, so that a re-configure that stages the same
# set does not date the manifest forward and relink both wasms for nothing.
set(FLIX_DATA_EXPECTED Ubuntu-Bold.ttf)
foreach(source IN LISTS FLIX_DATA_SOURCES)
  get_filename_component(name "${source}" NAME)
  list(APPEND FLIX_DATA_EXPECTED ${name})
endforeach()
set(FLIX_DATA_MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/staged_content.txt)
string(REPLACE ";" "\n" FLIX_DATA_EXPECTED_TEXT "${FLIX_DATA_EXPECTED}")
string(APPEND FLIX_DATA_EXPECTED_TEXT "\n")
set(FLIX_DATA_MANIFEST_EXISTING "")
if(EXISTS ${FLIX_DATA_MANIFEST})
  file(READ ${FLIX_DATA_MANIFEST} FLIX_DATA_MANIFEST_EXISTING)
endif()
if(NOT FLIX_DATA_MANIFEST_EXISTING STREQUAL FLIX_DATA_EXPECTED_TEXT)
  file(WRITE ${FLIX_DATA_MANIFEST} "${FLIX_DATA_EXPECTED_TEXT}")
endif()

# The whole set is staged FLAT, by bare file name, and that is what makes the
# references inside the files resolve. A map names its tilesets as siblings and
# a tileset names its tile art under `tiles/`; both readers look for them beside
# the map, and the client looks up a tile's art by bare name (sprites.cpp), so
# `maps/tileset.tsj` and `maps/tiles/grass_c_0.svg` both land directly in the
# data directory. What the author sees in Tiled is what is drawn, and that is
# only true if the same files ship.
#
# The JSON is staged with the whitespace between its tokens taken out
# (tools/json_minify.cpp): nearly half its bytes, and the maps' most of all,
# since Tiled indents them and spaces every tile id. Tokens are left exactly as
# written, so every reader parses the same values, and the content hash, which
# both sides take over the staged bytes, is the hash of the minified copies. The
# tool also parses each source with the game's reader first, so a file the
# server would refuse fails the build, at a line and column in the source.
# Like font_table, it runs natively on a native build and under Node on a web
# one.
#
# A plain `copy`, not `copy_if_different`, and a tool that writes every output
# on every run: the outputs must come out strictly newer than the inputs, or
# every build would see them as still out of date and relink the wasm for
# nothing. The DEPENDS list is what keeps this from running when no data
# changed.
#
# The prune runs first, and it is what keeps the directory equal to the content
# this tree declares rather than to the union of everything every configuration
# ever staged there. The web link embeds the directory whole, so without it a
# file that stops being content -- a replaced map, art a tileset no longer
# names -- goes on being shipped inside both wasms until someone deletes the
# build directory by hand. See cmake/prune_staged_content.cmake.
add_custom_command(
  OUTPUT ${FLIX_DATA_STAGED}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${FLIX_DATA_DIR}
  COMMAND ${CMAKE_COMMAND}
          -DFLIX_DATA_DIR=${FLIX_DATA_DIR}
          -DFLIX_DATA_MANIFEST=${FLIX_DATA_MANIFEST}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/prune_staged_content.cmake
  COMMAND ${CMAKE_COMMAND} -E copy ${FLIX_DATA_ART} ${FLIX_DATA_DIR}/
  COMMAND json_minify ${FLIX_DATA_DIR} ${FLIX_DATA_JSON}
  DEPENDS ${FLIX_DATA_SOURCES} ${FLIX_DATA_MANIFEST} json_minify
  COMMENT "Staging game content")

add_custom_target(flix_data ALL DEPENDS ${FLIX_DATA_STAGED})
add_dependencies(flowrix_client flix_data)
add_dependencies(flowrix_server flix_data)

# --- the web build's link step -----------------------------------------------
if(EMSCRIPTEN)
  # Content goes INSIDE the wasm, not beside it. --embed-file rather than
  # --preload-file, for three reasons: the client reads mobs.json, petals.json,
  # and the maps and their art synchronously during start(),
  # so there is nothing to gain from a separate fetch it would have to wait for
  # anyway; a single artifact cannot half-deploy, which a .wasm and a stale
  # .data next to it can; and the server build has no page to run a preload
  # from at all. The whole set is about 2MB with its JSON minified (3.7MB
  # before), the maps most of it, but it is nearly all text, and it deflates
  # with the rest of the module in the bundle.wasm.bin the page prefers
  # (scripts/build-web.js).
  #
  # The directory is embedded whole; each target below then excludes what it
  # has no use for. The patterns are matched against the staged files' full
  # paths.
  #
  # Every --embed-file and --exclude-file is written as one SHELL: option.
  # CMake de-duplicates a target's link options, so a second bare
  # "--exclude-file" or "--embed-file" is dropped and the argument after it
  # handed to emcc as an input file.
  set(FLIX_EMBED_DATA "SHELL:--embed-file \"${FLIX_DATA_DIR}@data\"")

  # The debug tools a page load can run instead of the game, embedded at /boot
  # in the two builds with a page (client/web/boot.h). Not game content: no
  # handshake hash covers them and the server has no use for them. Globbed --
  # a script dropped into the directory is a tool, and whatever sits beside it
  # (an emscripten program's .wasm) is a file it can fetch -- and named as
  # link dependencies, so editing any of them relinks.
  file(GLOB FLIX_BOOT_TOOLS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot/*)
  set(FLIX_EMBED_BOOT "SHELL:--embed-file \"${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot@boot\"")

  # Boot tools kept out of the repository: client/web/boot-local/ is ignored by
  # git and embedded, beside the ones above at /boot, in the two OFFLINE pages
  # only. Those are build products nobody commits (dist/offline*.html are
  # ignored too), so a tool dropped there runs in its builder's own copy and
  # never reaches dist/bundle.wasm -- the committed client every player
  # downloads -- whatever it is.
  file(GLOB FLIX_LOCAL_BOOT_TOOLS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot-local/*)
  set(FLIX_EMBED_LOCAL_BOOT "")
  if(FLIX_LOCAL_BOOT_TOOLS)
    set(FLIX_EMBED_LOCAL_BOOT "SHELL:--embed-file \"${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot-local@boot\"")
  endif()

  # The two pages' shells, as emcc is given them: each with the boot script's
  # view of the files (client/web/boot_files.js) written in where it says
  # @FLIX_BOOT_FILES_JS@, so the two pages share one copy of it. Generated at
  # configure time; editing any of the three re-runs the configure.
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot_files.js FLIX_BOOT_FILES_JS)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               ${CMAKE_CURRENT_SOURCE_DIR}/client/web/boot_files.js)
  set(FLIX_CLIENT_SHELL ${CMAKE_CURRENT_BINARY_DIR}/shells/client.html)
  set(FLIX_OFFLINE_SHELL ${CMAKE_CURRENT_BINARY_DIR}/shells/offline.html)
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/client/web/shell.html ${FLIX_CLIENT_SHELL} @ONLY)
  # A service worker must be available at its own URL even when serving
  # cpp/build-web directly, before scripts/build-web.js stages dist/.
  configure_file(client/web/push-worker.js push-worker.js COPYONLY)
  configure_file(client/web/icon-192.png icon-192.png COPYONLY)
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/offline/shell.html ${FLIX_OFFLINE_SHELL} @ONLY)

  # The page builds' glue defines createFlowrix(module) and nothing else, and
  # the shells call it with the object the game is to be. Not the default --
  # a glue that takes the page's global Module as its own -- because a boot
  # script may be an emscripten program too, and that one needs the global.
  set(FLIX_WEB_MODULARIZE "-sMODULARIZE=1" "-sEXPORT_NAME=createFlowrix")

  # The embed happens at LINK time, so the linked output is stale the moment a
  # staged data file is newer than it. Without this, editing mobs.json or
  # petals.json changes nothing you can see: the staging succeeds, the link is
  # skipped because no object file moved, and the wasm keeps the data it was
  # linked with. Naming the staged files as link dependencies is what makes a
  # data-only edit force a relink.
  set_property(TARGET flowrix_client APPEND PROPERTY LINK_DEPENDS
               ${FLIX_DATA_STAGED} ${FLIX_BOOT_TOOLS}
               ${CMAKE_CURRENT_SOURCE_DIR}/client/web/push.js)
  set_property(TARGET flowrix_server APPEND PROPERTY LINK_DEPENDS ${FLIX_DATA_STAGED}
               ${CMAKE_CURRENT_SOURCE_DIR}/server/node/pre_init.js
               ${CMAKE_CURRENT_SOURCE_DIR}/server/node/push.js
               ${CMAKE_CURRENT_SOURCE_DIR}/server/node/webhooks.js)

  # Shared by every web target, the asm.js offline page included -- so neither
  # -msimd128 (which wasm2js cannot translate; each wasm target passes it
  # itself) nor the memory size (each target states its own) belongs here.
  # Browser rendering stays in the browser's Canvas2D surfaces rather than a
  # Wasm software framebuffer.
  set(FLIX_WEB_LINK_OPTIONS
  "-sEXIT_RUNTIME=0"
  "-sMALLOC=mimalloc"
  )

  # Emscripten's own checks are the web half of the flavour: out-of-bounds
  # heap access, a stack overflow and a bad pointer passed to the runtime are
  # all silent corruption without them and a named error with them. Stated
  # either way rather than left to whatever the optimisation level implies.
  #
  # The link-time -O is a separate question from the compile-time one: it is
  # what runs wasm-opt over the module and minifies the glue. The client is the
  # half of this build whose frame rate pays for that, so a release link is
  # pinned at -O3 whatever the configuration's own flags say, and a dev link is
  # left to take them -- wasm-opt at -O3 is most of the wait on an incremental
  # relink, and there is nothing to measure in a build being iterated on.
  if(FLIX_BUILD STREQUAL "release")
    list(APPEND FLIX_WEB_LINK_OPTIONS "-sASSERTIONS=0")
    set(FLIX_WEB_CLIENT_OPT "-O3")
  else()
    list(APPEND FLIX_WEB_LINK_OPTIONS "-sASSERTIONS=1" "-sSTACK_OVERFLOW_CHECK=1")
    set(FLIX_WEB_CLIENT_OPT "")
  endif()

  target_compile_definitions(flix_shared PUBLIC FLIX_WEB_BUILD)

  # The web build's artifacts are what dist/ ships, and dist/ is served and run
  # by name: the page is index.html, the script beside it bundle.js, and the
  # program `npm start` runs server.js -- the names the TypeScript build used
  # before the C++ client and server took over, so nothing downstream (nginx,
  # pm2, the autoupdate zipball) has to learn new ones. Emscripten writes the
  # .wasm filename into the glue and the glue's filename into the page, so the
  # rename belongs here, at the link, rather than in a copy step afterwards.
  # Only the web build is renamed: the native binaries stay flowrix_client and
  # flowrix_server, which is what the parity rigs and the docs invoke.
  set_target_properties(flowrix_client PROPERTIES OUTPUT_NAME bundle SUFFIX ".html")
  set_target_properties(flowrix_server PROPERTIES OUTPUT_NAME server)
  target_compile_options(flowrix_client PRIVATE
   "-flto"
   "-fno-rtti"
   "-fno-exceptions"
  )
  target_compile_options(flowrix_server PRIVATE "-flto")
  # -flto on an executable reaches only that executable's own sources: here
  # main.cpp, while the game is in the libraries it links, which arrive as
  # finished wasm and are not optimised across. flix_server is the server's
  # half of them and links into nothing a browser runs but the offline page,
  # which links with -flto too. Release only, as the link's -O3 is: it adds
  # the whole server's LTO codegen to every relink. Measured on a 68-flower
  # world under Node it takes 5% off the tick; doing the same to flix_shared
  # would add about 1% more, and would change the client's code with it.
  if(FLIX_BUILD STREQUAL "release")
    target_compile_options(flix_server PRIVATE "-flto")
  endif()

  # Everything staged but the font, for the Canvas2D client: the page links the
  # same Ubuntu from Google Fonts and the browser draws every run in it, and
  # what the client needs of the face is its metrics, which are compiled in
  # (face_metrics.h). Skia sets text itself, so its client carries the face.
  if(FLIX_RENDERER STREQUAL "skia")
    set(FLIX_CLIENT_FONT_FILES "")
  else()
    set(FLIX_CLIENT_FONT_FILES "SHELL:--exclude-file *.ttf")
  endif()

  target_link_options(flowrix_client PRIVATE
    ${FLIX_WEB_LINK_OPTIONS}
    # Every draw goes through the page's own 2D context, or, built with Skia,
    # through the one WebGL context canvas_skia.cpp makes for itself. Either
    # way there is no SDL or GL compatibility backend in this target.
    "-sENVIRONMENT=web"
    # The newer filesystem, for its pluggable backends: the client mounts one
    # of its own over browser storage so that a reload does not forget the
    # settings and the session token. The legacy FS has no equivalent that
    # works here -- IDBFS is asynchronous and needs an explicit syncfs, and
    # WasmFS's own OPFS backend needs threads, which a client that draws every
    # frame through the page's 2D context cannot have.
    "-sWASMFS"
    "-flto"
    "-msimd128"
    "-sEVAL_CTORS=0"
    "-sWASM_BIGINT"
    "-sALLOW_MEMORY_GROWTH=1"
    "-sINITIAL_MEMORY=128MB"
    ${FLIX_WEB_CLIENT_OPT}
    ${FLIX_EMBED_DATA}
    ${FLIX_CLIENT_FONT_FILES}
    ${FLIX_EMBED_BOOT}
    # For a boot script (client/web/shell.html): the page loads the runtime
    # without starting main() and calls it when the script starts the game,
    # and the script's fetch reads data/, boot/ and persist/ through FS.
    "-sEXPORTED_RUNTIME_METHODS=['callMain','FS']"
    "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/client/web/pre_init.js\""
    "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/client/web/push.js\""
    ${FLIX_WEB_MODULARIZE}
    "--shell-file" "${FLIX_CLIENT_SHELL}")
  set_property(TARGET flowrix_client APPEND PROPERTY LINK_DEPENDS "${FLIX_CLIENT_SHELL}")

  # The server runs under Node, where it can listen. It is the same program as
  # the native one -- the same tick, the same systems, the same database -- and
  # differs only in what carries the bytes: net/web_channel.cpp accepts
  # WebSocket and, when a certificate is configured, WebTransport sessions.
  # .js, not .mjs: the emitted module has to be CommonJS, because the server
  # reaches for Node's built-ins -- `fs`, `path`, `crypto`, `http`/`https`, `os`
  # and `child_process` -- with require() from inside EM_JS and EM_ASM. Those
  # are all it requires; the WebSocket server is written out in
  # net/web_channel.cpp rather than taken from npm. The one package it ever
  # loads is @fails-components/webtransport, by dynamic import and only for
  # WebTransport, and without it the server still serves WebSocket -- so what
  # dist/ needs beside it to run is nothing at all.
  target_link_options(flowrix_server PRIVATE
    ${FLIX_WEB_LINK_OPTIONS}
    "-sENVIRONMENT=node"
    # Emscripten's default stack is 64KB, against the 8MB a native thread gets,
    # and the JSON parser and the Json destructor both recurse once per level
    # of the document. The account database nests deeply enough that the
    # default stack runs out part-way through loading a real one -- silently,
    # in a release build, as an out-of-bounds access with no name on it. The
    # parser's own kMaxDepth of 200 is the bound on how far this has to go.
    "-sSTACK_SIZE=8388608"
    "-sINITIAL_MEMORY=768MB"
    "-sALLOW_MEMORY_GROWTH=1"
    # The database is a real file that has to survive a restart, so the one
    # directory it lives in is mounted from the host filesystem. Everything
    # else -- all of the embedded content above -- stays in memory.
    "-sFORCE_FILESYSTEM=1"
    # What a crash leaves in the log: a [crash] report with the error and a
    # deep stack, in place of Node's default, which printed the whole one-line
    # glue. --profiling-funcs keeps the wasm's function names, which a release
    # link otherwise strips, so that stack names the C++ it ran through rather
    # than wasm-function[1234]. It costs the size of the names, and nothing
    # per tick.
    "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/server/node/pre_init.js\""
    "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/server/node/push.js\""
    "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/server/node/webhooks.js\""
    "--profiling-funcs"
    "-flto"
    "-msimd128"
    "-sEVAL_CTORS=0"
    "-lnodefs.js"
    "-sWASM_BIGINT"
    "-sEXPORTED_RUNTIME_METHODS=['FS','ccall']"
    "-O3"
    ${FLIX_EMBED_DATA}
    # The server sets no text and draws nothing: of the staged files it reads
    # only the JSON. The SVG art -- tiles, map props, the title backdrops --
    # it refers to by name, in what it sends the client, and never opens.
    "SHELL:--exclude-file *.ttf"
    "SHELL:--exclude-file *.svg")

  # --- the offline build -----------------------------------------------------
  # Both halves in one wasm, in one page, in one file. offline/main.cpp starts
  # a GameServer and an App and steps them from one frame callback; the server
  # listens on an in-page port and the client dials it, so the transport, the
  # protocol and both programs are the ones above, unchanged.
  #
  # -sSINGLE_FILE is what makes it one file: the wasm is embedded in the
  # script and the script in the page, and nothing is fetched -- which is the
  # whole requirement, because a page opened from disk (file://) may not fetch
  # a .wasm beside itself. The content is embedded as for the other two, and
  # this is the one build that keeps the font in it: the TTF is registered
  # with the document at startup, so the page loads nothing from the network
  # either. The client still measures from the compiled-in table, as the
  # online one does.
  # WASMFS, for the client's storage-backed mount; the server's stack size,
  # because this wasm carries the server's JSON parser too. The linked output
  # is offline.html; the .js and .wasm that would otherwise sit beside it do
  # not exist.
  #
  # Everything the two offline links share. They differ in one thing -- what
  # they compile the module TO -- and stating the rest once is what keeps the
  # asm.js page the same program as the wasm one rather than a second
  # configuration that drifts.
  set(FLIX_OFFLINE_LINK_OPTIONS
    ${FLIX_WEB_LINK_OPTIONS}
    "-sENVIRONMENT=web"
    "-sWASMFS"
    "-sSINGLE_FILE=1"
    "-sSTACK_SIZE=4194304"
    # Without these the link takes emscripten's default: 16MB that cannot
    # grow, which the embedded content and mimalloc's first arenas exhaust
    # before main() -- the asm.js page aborted with an OOM on launch for as
    # long as it went without them.
    "-sALLOW_MEMORY_GROWTH=1"
    "-sINITIAL_MEMORY=684MB"
    "-flto"
    "-sEVAL_CTORS=0"
    "-fno-rtti"
    ${FLIX_WEB_CLIENT_OPT}
    ${FLIX_EMBED_DATA}
    ${FLIX_EMBED_BOOT}
    ${FLIX_EMBED_LOCAL_BOOT}
    # The page holds main() back while a boot script runs in its place, and
    # the script's startGame() is what calls it; the script's fetch reads the
    # file system through FS (offline/shell.html).
    "-sEXPORTED_RUNTIME_METHODS=['callMain','FS']"
    ${FLIX_WEB_MODULARIZE}
    "--shell-file" "${FLIX_OFFLINE_SHELL}")

  add_executable(flowrix_offline offline/main.cpp)
  target_link_libraries(flowrix_offline PRIVATE flix_server flix_client)
  add_dependencies(flowrix_offline flix_data)
  set_target_properties(flowrix_offline PROPERTIES OUTPUT_NAME offline SUFFIX ".html")
  set_property(TARGET flowrix_offline APPEND PROPERTY LINK_DEPENDS
               ${FLIX_DATA_STAGED} ${FLIX_BOOT_TOOLS}
               ${FLIX_LOCAL_BOOT_TOOLS})
  set_property(TARGET flowrix_offline APPEND PROPERTY LINK_DEPENDS "${FLIX_OFFLINE_SHELL}")
  target_compile_options(flowrix_offline PRIVATE
   "-flto"
   "-fno-rtti"
  )
  target_link_options(flowrix_offline PRIVATE
    ${FLIX_OFFLINE_LINK_OPTIONS}
    "-msimd128")

  # --- the offline build, without WebAssembly --------------------------------
  # The same page for a browser that has no wasm engine: -sWASM=0 runs the
  # linked module through wasm2js, which rewrites it into the JavaScript the
  # asm.js era compiled to, and the glue carries its own WebAssembly shim so
  # nothing reaches for the engine's. With -sSINGLE_FILE that is still one
  # HTML file that opens from disk -- a couple of megabytes larger than the
  # wasm page, and slower to start and to run, which is the trade for playing
  # at all where wasm is off or missing.
  #
  # Two things this link must NOT have, both of which the wasm page does:
  #   * -msimd128. wasm2js cannot translate SIMD instructions, and the link
  #     fails outright if -flto's codegen emits any. Nothing here writes
  #     intrinsics, so dropping the flag costs nothing but the autovectoriser.
  #   * a place in `all`. wasm2js re-codegens the whole module and takes
  #     minutes, so this target is built by name (`npm run build:offline:asmjs`)
  #     and never as a side effect of building something else.
  #
  # Not built with Skia at all: the prebuilt is compiled with SIMD, which is
  # the first of the two.
  if(NOT FLIX_RENDERER STREQUAL "skia")
    add_executable(flowrix_offline_asmjs EXCLUDE_FROM_ALL offline/main.cpp)
    target_link_libraries(flowrix_offline_asmjs PRIVATE flix_server flix_client)
    add_dependencies(flowrix_offline_asmjs flix_data)
    set_target_properties(flowrix_offline_asmjs PROPERTIES
                          OUTPUT_NAME offline-asmjs SUFFIX ".html")
    set_property(TARGET flowrix_offline_asmjs APPEND PROPERTY LINK_DEPENDS
                 ${FLIX_DATA_STAGED} ${FLIX_BOOT_TOOLS}
                 ${FLIX_LOCAL_BOOT_TOOLS})
    set_property(TARGET flowrix_offline_asmjs APPEND PROPERTY LINK_DEPENDS "${FLIX_OFFLINE_SHELL}")
    target_compile_options(flowrix_offline_asmjs PRIVATE
     "-flto"
     "-fno-rtti"
    )
    target_link_options(flowrix_offline_asmjs PRIVATE
      ${FLIX_OFFLINE_LINK_OPTIONS}
      "-sWASM=0")
  endif()
endif()

# --- tools -------------------------------------------------------------------
# Native only. svg_smoke and raster_parity write a PPM from the headless
# rasterizer; bot_probe and projectile_bench boot the real server;
# mob_render_bench and hitbox_fit draw through the client's own renderer.
if(NOT EMSCRIPTEN)
# Every mob and petal artwork in the staged mobs.json and petals.json, drawn
# through the SVG compiler onto one contact sheet. The staged directory rides
# in as FLIX_TEST_DATA_DIR, as it does for bot_probe and hitbox_fit, and the
# staging runs first, so the sheet is of the content this build ships. See
# the file's own header.
add_executable(svg_smoke tools/svg_smoke.cpp)
target_link_libraries(svg_smoke PRIVATE flix_shared cpp_canvas)
target_compile_definitions(svg_smoke PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(svg_smoke flix_data)

# The rasterizer's fingerprint. Build it either side of a canvas.cpp change and
# diff the two PPMs: the coverage maths is not what any of those changes are
# for, so a correct one moves no bytes at all. See the file's own header.
add_executable(raster_parity tools/raster_parity.cpp)
target_link_libraries(raster_parity PRIVATE cpp_canvas)

# The bot controller's fingerprint. Runs a real server with a real bot
# population for a few simulated minutes and prints what they did -- how often
# they had something in reach, how often they walked into it, how much ground
# they covered. A controller change that reads better has to move these.
add_executable(bot_probe tools/bot_probe.cpp)
target_link_libraries(bot_probe PRIVATE flix_server flix_client)
target_compile_definitions(bot_probe PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(bot_probe flix_data)

# The database editor's account search, run over the database's backups: which
# snapshots an account had something in. Reads them as JSON and writes
# nothing. See the file's own header.
add_executable(backup_search tools/backup_search.cpp)
target_link_libraries(backup_search PRIVATE flix_server)
target_compile_definitions(backup_search PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(backup_search flix_data)

# What a loadout full of projectile petals costs a server tick, in
# milliseconds -- the figure behind "one flower on full gas lags everyone".
# See the file's own header.
add_executable(projectile_bench tools/projectile_bench.cpp)
target_link_libraries(projectile_bench PRIVATE flix_server flix_client)
target_compile_definitions(projectile_bench PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(projectile_bench flix_data)

# What a crowded fight costs the server, phase by phase, combat's steps
# included: dozens of flowers on shooters in one biome with a field of mobs
# around them. See the file's own header.
add_executable(combat_bench tools/combat_bench.cpp)
target_link_libraries(combat_bench PRIVATE flix_server flix_client)
target_compile_definitions(combat_bench PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(combat_bench flix_data)

# Every petal's damage and heal per second, measured on the real server
# against pinned rocks of its tier, plain and with a lentil. See the file's
# own header.
add_executable(petal_dps tools/petal_dps.cpp)
target_link_libraries(petal_dps PRIVATE flix_server flix_client)
target_compile_definitions(petal_dps PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(petal_dps flix_data)

# What one mob type costs the mob layer, in milliseconds -- the figure that
# says whether a mob is drawing something expensive every frame. See the
# file's own header.
add_executable(mob_render_bench tools/mob_render_bench.cpp)
target_link_libraries(mob_render_bench PRIVATE flix_client cpp_canvas)
add_dependencies(mob_render_bench flix_data)

# The visual_scale and visualOffsetX/Y that put each mob's artwork on its
# hitbox, measured through the client's own sprite path. Reads mobs.json from
# the source tree, so an edit is measured without a rebuild. See the file's
# own header.
add_executable(hitbox_fit tools/hitbox_fit.cpp)
target_link_libraries(hitbox_fit PRIVATE flix_client cpp_canvas)
target_compile_definitions(hitbox_fit PRIVATE
  FLIX_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../data"
  FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(hitbox_fit flix_data)

# Rescales each petal's health, damage and healing so its power per unit of
# drop rate is what it was in the first C++ version (99c0694e), whose content
# is snapshotted beside it. Reads and, with --write, patches the source tree's
# data/petals.json. See the file's own header.
add_executable(petal_balance tools/petal_balance.cpp)
target_link_libraries(petal_balance PRIVATE flix_shared)
target_compile_definitions(petal_balance PRIVATE
  FLIX_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../data"
  FLIX_BASELINE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/tools/petal_balance_baseline.json")

# --- tests -------------------------------------------------------------------
enable_testing()
# Globbed deliberately: tests are added often and a stale list is a test that
# silently stops running. CONFIGURE_DEPENDS re-globs when the directory changes.
file(GLOB FLIX_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp)
add_executable(flix_tests ${FLIX_TEST_SOURCES})
# Tests cover both halves, including the end-to-end ones that run a real
# server and real clients over loopback.
target_link_libraries(flix_tests PRIVATE flix_server flix_client)
target_compile_definitions(flix_tests PRIVATE FLIX_TEST_DATA_DIR="${FLIX_DATA_DIR}")
add_dependencies(flix_tests flix_data)
add_test(NAME flix_tests COMMAND flix_tests)
endif()

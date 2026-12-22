// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/render/sprites.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string_view>

#include "client/render/art_cache.h"
#include "client/ui/draw.h"
#include "shared/game/config.h"
#include "shared/game/constants.h"

namespace flix {

namespace {

/// The fallback fill for a sprite that could not be compiled. Config colours
/// are stored as 0xRRGGBBAA by the loader; the drawing layer works in RGB.
/// Get the RGB.
/// Time O(1), space O(1).
std::uint32_t rgbOf(std::uint32_t rgba) {
    return rgba >> 8;
}

/// The sponge MOB's artwork: flooooio's MobRendererSponge (body, outline,
/// pores, all nonzero fills, art radius 25), transcribed verbatim from
/// `src/sponge_svg.ts`. Its outline and pores are flooooio's darkened(body,
/// 0.19) in mobs.json. The sponge PETAL is gardn's drawing, a document of its
/// own in petals.json.
///
/// Every sponge is the same 300-line vector in one of three palettes, picked
/// per entity as flooooio does, so mobs.json carries a
/// `$sponge:<body>,<detail>[,<id>]` palette marker -- several of them, `;`
/// between -- instead of copies of the path data. The browser build expanded
/// it in resolveSpongeImage() as it loaded the configs, and resolveArtwork()
/// below does here. Handing that marker straight to the SVG compiler is what
/// left the sponges painting as flat discs.
constexpr const char* kSpongeArt =
    R"SVG(<svg xmlns="http://www.w3.org/2000/svg" width="32" height="32" viewBox="-40 -40 80 80"${idAttr}>
  
  <path fill="${bodyColor}" d="
    M 30 0 
    Q 32.53 0.54 33.93 2.7 
    Q 35.34 4.87 34.8 7.4 
    Q 34.27 9.93 32.1 11.33 
    Q 29.93 12.74 27.41 12.2 
    Q 29.5 13.72 29.9 16.27 
    Q 30.3 18.82 28.79 20.91 
    Q 27.27 23 24.72 23.41 
    Q 22.16 23.81 20.07 22.29 
    Q 20.07 22.29 20.07 22.29 
    Q 21.37 24.53 20.7 27.03 
    Q 20.03 29.52 17.79 30.81 
    Q 15.55 32.11 13.06 31.44 
    Q 10.56 30.77 9.27 28.53 
    Q 9.54 31.1 7.91 33.11 
    Q 6.29 35.12 3.72 35.39 
    Q 1.15 35.66 -0.86 34.03 
    Q -2.87 32.41 -3.14 29.84 
    Q -3.93 32.29 -6.24 33.47 
    Q -8.54 34.64 -11 33.84 
    Q -13.45 33.04 -14.63 30.74 
    Q -15.8 28.44 -15 25.98 
    Q -16.73 27.9 -19.31 28.04 
    Q -21.89 28.17 -23.81 26.44 
    Q -25.73 24.71 -25.86 22.13 
    Q -26 19.55 -24.27 17.63 
    Q -26.63 18.68 -29.04 17.76 
    Q -31.45 16.83 -32.51 14.47 
    Q -33.56 12.11 -32.63 9.7 
    Q -31.7 7.29 -29.34 6.24 
    Q -31.93 6.24 -33.75 4.41 
    Q -35.58 2.58 -35.58 0 
    Q -35.58 -2.58 -33.75 -4.41 
    Q -31.93 -6.24 -29.34 -6.24 
    Q -31.7 -7.29 -32.63 -9.7 
    Q -33.56 -12.11 -32.51 -14.47 
    Q -31.45 -16.83 -29.04 -17.76 
    Q -26.63 -18.68 -24.27 -17.63 
    Q -26 -19.55 -25.86 -22.13 
    Q -25.73 -24.71 -23.81 -26.44 
    Q -21.89 -28.17 -19.31 -28.04 
    Q -16.73 -27.9 -15 -25.98 
    Q -15.8 -28.44 -14.63 -30.74 
    Q -13.45 -33.04 -11 -33.84 
    Q -8.54 -34.64 -6.24 -33.47 
    Q -3.93 -32.29 -3.14 -29.84 
    Q -2.87 -32.41 -0.86 -34.03 
    Q 1.15 -35.66 3.72 -35.39 
    Q 6.29 -35.12 7.91 -33.11 
    Q 9.54 -31.1 9.27 -28.53 
    Q 10.56 -30.77 13.06 -31.44 
    Q 15.55 -32.11 17.79 -30.81 
    Q 20.03 -29.52 20.7 -27.03 
    Q 21.37 -24.53 20.07 -22.29 
    Q 22.16 -23.81 24.72 -23.41 
    Q 27.27 -23 28.79 -20.91 
    Q 30.3 -18.82 29.9 -16.27 
    Q 29.5 -13.72 27.41 -12.2 
    Q 27.41 -12.2 27.41 -12.2 
    Q 29.93 -12.74 32.1 -11.33 
    Q 34.27 -9.92 34.8 -7.4 
    Q 35.34 -4.87 33.93 -2.7 
    Q 32.53 -0.54 30 0 
    L 30 0 Z" />

  <path fill="${detailColor}" d="
    M 30.42 -1.96 
    Q 33.75 -1.25 35.61 1.61 
    Q 37.47 4.48 36.76 7.81 
    Q 36.05 11.15 33.19 13.01 
    Q 30.33 14.87 26.99 14.16 
    L 27.41 12.2 
    L 28.58 10.58 
    Q 31.34 12.59 31.88 15.96 
    Q 32.41 19.33 30.4 22.09 
    Q 28.4 24.85 25.03 25.38 
    Q 21.66 25.92 18.9 23.91 
    L 20.07 22.29 
    L 21.81 21.29 
    Q 23.51 24.25 22.63 27.55 
    Q 21.75 30.84 18.79 32.55 
    Q 15.84 34.25 12.54 33.37 
    Q 9.24 32.49 7.54 29.53 
    L 9.27 28.53 
    L 11.26 28.32 
    Q 11.62 31.72 9.47 34.37 
    Q 7.32 37.02 3.93 37.38 
    Q 0.54 37.73 -2.12 35.59 
    Q -4.77 33.44 -5.12 30.04 
    L -3.14 29.84 
    L -1.23 30.45 
    Q -2.29 33.7 -5.33 35.25 
    Q -8.37 36.8 -11.61 35.74 
    Q -14.86 34.69 -16.41 31.65 
    Q -17.96 28.61 -16.9 25.36 
    L -15 25.98 
    L -13.51 27.32 
    Q -15.8 29.85 -19.2 30.03 
    Q -22.61 30.21 -25.15 27.93 
    Q -27.68 25.65 -27.86 22.24 
    Q -28.04 18.83 -25.76 16.3 
    L -24.27 17.63 
    L -23.46 19.46 
    Q -26.57 20.85 -29.76 19.63 
    Q -32.94 18.4 -34.33 15.29 
    Q -35.72 12.17 -34.5 8.98 
    Q -33.27 5.8 -30.16 4.41 
    L -29.34 6.24 
    L -29.34 8.24 
    Q -32.76 8.24 -35.17 5.82 
    Q -37.58 3.41 -37.58 0 
    Q -37.58 -3.41 -35.17 -5.82 
    Q -32.76 -8.24 -29.34 -8.24 
    L -29.34 -6.24 
    L -30.16 -4.41 
    Q -33.27 -5.8 -34.5 -8.98 
    Q -35.72 -12.17 -34.33 -15.29 
    Q -32.94 -18.4 -29.76 -19.63 
    Q -26.57 -20.85 -23.46 -19.46 
    L -24.27 -17.63 
    L -25.76 -16.3 
    Q -28.04 -18.83 -27.86 -22.24 
    Q -27.68 -25.65 -25.15 -27.93 
    Q -22.61 -30.21 -19.2 -30.03 
    Q -15.8 -29.85 -13.51 -27.32 
    L -15 -25.98 
    L -16.9 -25.36 
    Q -17.96 -28.61 -16.41 -31.65 
    Q -14.86 -34.69 -11.61 -35.74 
    Q -8.37 -36.8 -5.33 -35.25 
    Q -2.29 -33.7 -1.23 -30.45 
    L -3.14 -29.84 
    L -5.12 -30.04 
    Q -4.77 -33.44 -2.12 -35.59 
    Q 0.54 -37.73 3.93 -37.38 
    Q 7.32 -37.02 9.47 -34.37 
    Q 11.62 -31.72 11.26 -28.32 
    L 9.27 -28.53 
    L 7.54 -29.53 
    Q 9.24 -32.49 12.54 -33.37 
    Q 15.84 -34.25 18.79 -32.55 
    Q 21.75 -30.84 22.63 -27.54 
    Q 23.51 -24.25 21.81 -21.29 
    L 20.07 -22.29 
    L 18.9 -23.91 
    Q 21.66 -25.92 25.03 -25.38 
    Q 28.4 -24.85 30.4 -22.09 
    Q 32.41 -19.33 31.88 -15.96 
    Q 31.34 -12.59 28.58 -10.58 
    L 27.41 -12.2 
    L 26.99 -14.16 
    Q 30.33 -14.87 33.19 -13.01 
    Q 36.05 -11.15 36.76 -7.81 
    Q 37.47 -4.48 35.61 -1.61 
    Q 33.75 1.25 30.42 1.96 
    L 30 0 
    L 30.42 -1.96 
    L 30.42 -1.96 Z 
    M 29.58 1.96 
    Q 29 1.83 28.59 1.41 
    Q 28.17 1 28.04 0.42 
    Q 27.87 -0.39 28.32 -1.09 
    Q 28.77 -1.78 29.58 -1.96 
    Q 31.3 -2.32 32.26 -3.79 
    Q 33.21 -5.27 32.85 -6.98 
    Q 32.48 -8.7 31.01 -9.65 
    Q 29.54 -10.61 27.82 -10.25 
    Q 27.24 -10.12 26.69 -10.33 
    Q 26.14 -10.55 25.79 -11.03 
    Q 25.3 -11.7 25.43 -12.51 
    Q 25.56 -13.33 26.23 -13.82 
    Q 27.65 -14.85 27.93 -16.59 
    Q 28.2 -18.32 27.17 -19.74 
    Q 26.14 -21.16 24.4 -21.43 
    Q 22.67 -21.71 21.25 -20.68 
    Q 20.77 -20.33 20.18 -20.3 
    Q 19.59 -20.27 19.07 -20.56 
    Q 18.36 -20.98 18.14 -21.78 
    Q 17.93 -22.58 18.34 -23.29 
    Q 19.22 -24.81 18.77 -26.51 
    Q 18.31 -28.21 16.79 -29.08 
    Q 15.27 -29.96 13.58 -29.51 
    Q 11.88 -29.05 11 -27.53 
    Q 10.71 -27.02 10.18 -26.75 
    Q 9.65 -26.48 9.06 -26.54 
    Q 8.24 -26.63 7.72 -27.27 
    Q 7.19 -27.92 7.28 -28.74 
    Q 7.46 -30.49 6.36 -31.85 
    Q 5.26 -33.21 3.51 -33.4 
    Q 1.76 -33.58 0.4 -32.48 
    Q -0.96 -31.37 -1.15 -29.63 
    Q -1.21 -29.04 -1.58 -28.58 
    Q -1.95 -28.12 -2.52 -27.93 
    Q -3.31 -27.68 -4.04 -28.05 
    Q -4.78 -28.43 -5.04 -29.22 
    Q -5.58 -30.89 -7.14 -31.68 
    Q -8.71 -32.48 -10.38 -31.94 
    Q -12.05 -31.4 -12.84 -29.83 
    Q -13.64 -28.27 -13.1 -26.6 
    Q -12.91 -26.04 -13.07 -25.46 
    Q -13.22 -24.89 -13.66 -24.49 
    Q -14.28 -23.94 -15.1 -23.98 
    Q -15.93 -24.03 -16.49 -24.64 
    Q -17.66 -25.95 -19.41 -26.04 
    Q -21.17 -26.13 -22.47 -24.96 
    Q -23.77 -23.78 -23.87 -22.03 
    Q -23.96 -20.28 -22.78 -18.97 
    Q -22.39 -18.53 -22.3 -17.95 
    Q -22.2 -17.36 -22.44 -16.82 
    Q -22.78 -16.06 -23.55 -15.77 
    Q -24.33 -15.47 -25.08 -15.81 
    Q -26.69 -16.52 -28.33 -15.89 
    Q -29.96 -15.26 -30.68 -13.66 
    Q -31.39 -12.06 -30.76 -10.42 
    Q -30.13 -8.78 -28.53 -8.06 
    Q -27.99 -7.82 -27.67 -7.33 
    Q -27.34 -6.83 -27.34 -6.24 
    Q -27.34 -5.41 -27.93 -4.82 
    Q -28.52 -4.24 -29.34 -4.24 
    Q -31.1 -4.24 -32.34 -3 
    Q -33.58 -1.76 -33.58 0 
    Q -33.58 1.76 -32.34 3 
    Q -31.1 4.24 -29.34 4.24 
    Q -28.75 4.24 -28.26 4.56 
    Q -27.76 4.88 -27.52 5.42 
    Q -27.18 6.18 -27.48 6.95 
    Q -27.77 7.73 -28.53 8.06 
    Q -30.13 8.78 -30.76 10.42 
    Q -31.39 12.06 -30.68 13.66 
    Q -29.96 15.26 -28.33 15.89 
    Q -26.69 16.52 -25.08 15.81 
    Q -24.54 15.57 -23.96 15.66 
    Q -23.37 15.75 -22.93 16.15 
    Q -22.32 16.7 -22.27 17.53 
    Q -22.23 18.36 -22.78 18.97 
    Q -23.96 20.28 -23.87 22.03 
    Q -23.77 23.78 -22.47 24.96 
    Q -21.17 26.13 -19.41 26.04 
    Q -17.66 25.95 -16.49 24.64 
    Q -16.09 24.2 -15.52 24.05 
    Q -14.95 23.9 -14.38 24.08 
    Q -13.59 24.33 -13.22 25.07 
    Q -12.84 25.81 -13.1 26.6 
    Q -13.64 28.27 -12.84 29.83 
    Q -12.05 31.4 -10.38 31.94 
    Q -8.71 32.48 -7.14 31.68 
    Q -5.58 30.89 -5.04 29.22 
    Q -4.85 28.65 -4.39 28.28 
    Q -3.93 27.91 -3.34 27.85 
    Q -2.52 27.76 -1.88 28.28 
    Q -1.23 28.8 -1.15 29.63 
    Q -0.96 31.37 0.4 32.48 
    Q 1.76 33.58 3.51 33.4 
    Q 5.26 33.21 6.36 31.85 
    Q 7.46 30.49 7.28 28.74 
    Q 7.22 28.15 7.49 27.62 
    Q 7.76 27.1 8.27 26.8 
    Q 8.99 26.39 9.79 26.6 
    Q 10.59 26.81 11 27.53 
    Q 11.88 29.05 13.58 29.51 
    Q 15.27 29.96 16.79 29.08 
    Q 18.31 28.21 18.77 26.51 
    Q 19.22 24.81 18.34 23.29 
    Q 18.05 22.78 18.08 22.19 
    Q 18.11 21.6 18.46 21.12 
    Q 18.94 20.45 19.76 20.32 
    Q 20.58 20.19 21.25 20.68 
    Q 22.67 21.71 24.4 21.43 
    Q 26.14 21.16 27.17 19.74 
    Q 28.2 18.32 27.93 16.59 
    Q 27.65 14.85 26.23 13.82 
    Q 25.75 13.47 25.54 12.92 
    Q 25.33 12.37 25.45 11.79 
    Q 25.62 10.98 26.32 10.52 
    Q 27.01 10.07 27.82 10.25 
    Q 29.54 10.61 31.01 9.65 
    Q 32.48 8.7 32.85 6.98 
    Q 33.21 5.27 32.26 3.79 
    Q 31.3 2.32 29.58 1.96 
    L 29.58 1.96 Z" />

  <path fill="${detailColor}" d="
    M 5 0 L 8 0 Q 8 1.24 7.12 2.12 Q 6.24 3 5 3 Q 3.76 3 2.88 2.12 Q 2 1.24 2 0 Q 2 -1.24 2.88 -2.12 Q 3.76 -3 5 -3 Q 6.24 -3 7.12 -2.12 Q 8 -1.24 8 0 
    M 12 0 L 16 0 Q 16 1.66 14.83 2.83 Q 13.66 4 12 4 Q 10.34 4 9.17 2.83 Q 8 1.66 8 0 Q 8 -1.66 9.17 -2.83 Q 10.34 -4 12 -4 Q 13.66 -4 14.83 -2.83 Q 16 -1.66 16 0 
    M 22 0 L 27 0 Q 27 2.07 25.54 3.54 Q 24.07 5 22 5 Q 19.93 5 18.46 3.54 Q 17 2.07 17 0 Q 17 -2.07 18.46 -3.54 Q 19.93 -5 22 -5 Q 24.07 -5 25.54 -3.54 Q 27 -2.07 27 0 
    M 1.55 4.76 L 4.55 4.76 Q 4.55 6 3.67 6.88 Q 2.79 7.76 1.55 7.76 Q 0.3 7.76 -0.58 6.88 Q -1.45 6 -1.45 4.76 Q -1.45 3.51 -0.58 2.63 Q 0.3 1.76 1.55 1.76 Q 2.79 1.76 3.67 2.63 Q 4.55 3.51 4.55 4.76 
    M 3.71 11.41 L 7.71 11.41 Q 7.71 13.07 6.54 14.24 Q 5.37 15.41 3.71 15.41 Q 2.05 15.41 0.88 14.24 Q -0.29 13.07 -0.29 11.41 Q -0.29 9.76 0.88 8.58 Q 2.05 7.41 3.71 7.41 Q 5.37 7.41 6.54 8.58 Q 7.71 9.76 7.71 11.41 
    M 6.8 20.92 L 11.8 20.92 Q 11.8 22.99 10.33 24.46 Q 8.87 25.92 6.8 25.92 Q 4.73 25.92 3.26 24.46 Q 1.8 22.99 1.8 20.92 Q 1.8 18.85 3.26 17.39 Q 4.73 15.92 6.8 15.92 Q 8.87 15.92 10.33 17.39 Q 11.8 18.85 11.8 20.92 
    M -4.05 2.94 L -1.05 2.94 Q -1.05 4.18 -1.92 5.06 Q -2.8 5.94 -4.05 5.94 Q -5.29 5.94 -6.17 5.06 Q -7.05 4.18 -7.05 2.94 Q -7.05 1.7 -6.17 0.82 Q -5.29 -0.06 -4.05 -0.06 Q -2.8 -0.06 -1.92 0.82 Q -1.05 1.7 -1.05 2.94 
    M -9.71 7.05 L -5.71 7.05 Q -5.71 8.71 -6.88 9.88 Q -8.05 11.05 -9.71 11.05 Q -11.37 11.05 -12.54 9.88 Q -13.71 8.71 -13.71 7.05 Q -13.71 5.4 -12.54 4.22 Q -11.37 3.05 -9.71 3.05 Q -8.05 3.05 -6.88 4.22 Q -5.71 5.4 -5.71 7.05 
    M -17.8 12.93 L -12.8 12.93 Q -12.8 15 -14.26 16.47 Q -15.73 17.93 -17.8 17.93 Q -19.87 17.93 -21.33 16.47 Q -22.8 15 -22.8 12.93 Q -22.8 10.86 -21.33 9.4 Q -19.87 7.93 -17.8 7.93 Q -15.73 7.93 -14.26 9.4 Q -12.8 10.86 -12.8 12.93 
    M -4.05 -2.94 L -1.05 -2.94 Q -1.05 -1.7 -1.92 -0.82 Q -2.8 0.06 -4.05 0.06 Q -5.29 0.06 -6.17 -0.82 Q -7.05 -1.7 -7.05 -2.94 Q -7.05 -4.18 -6.17 -5.06 Q -5.29 -5.94 -4.05 -5.94 Q -2.8 -5.94 -1.92 -5.06 Q -1.05 -4.18 -1.05 -2.94 
    M -9.71 -7.05 L -5.71 -7.05 Q -5.71 -5.4 -6.88 -4.22 Q -8.05 -3.05 -9.71 -3.05 Q -11.37 -3.05 -12.54 -4.22 Q -13.71 -5.4 -13.71 -7.05 Q -13.71 -8.71 -12.54 -9.88 Q -11.37 -11.05 -9.71 -11.05 Q -8.05 -11.05 -6.88 -9.88 Q -5.71 -8.71 -5.71 -7.05 
    M -17.8 -12.93 L -12.8 -12.93 Q -12.8 -10.86 -14.26 -9.4 Q -15.73 -7.93 -17.8 -7.93 Q -19.87 -7.93 -21.33 -9.4 Q -22.8 -10.86 -22.8 -12.93 Q -22.8 -15 -21.33 -16.47 Q -19.87 -17.93 -17.8 -17.93 Q -15.73 -17.93 -14.26 -16.47 Q -12.8 -15 -12.8 -12.93 
    M 1.55 -4.76 L 4.55 -4.76 Q 4.55 -3.51 3.67 -2.63 Q 2.79 -1.76 1.55 -1.76 Q 0.3 -1.76 -0.58 -2.63 Q -1.45 -3.51 -1.45 -4.76 Q -1.45 -6 -0.58 -6.88 Q 0.3 -7.76 1.55 -7.76 Q 2.79 -7.76 3.67 -6.88 Q 4.55 -6 4.55 -4.76 
    M 3.71 -11.41 L 7.71 -11.41 Q 7.71 -9.76 6.54 -8.58 Q 5.37 -7.41 3.71 -7.41 Q 2.05 -7.41 0.88 -8.58 Q -0.29 -9.76 -0.29 -11.41 Q -0.29 -13.07 0.88 -14.24 Q 2.05 -15.41 3.71 -15.41 Q 5.37 -15.41 6.54 -14.24 Q 7.71 -13.07 7.71 -11.41 
    M 6.8 -20.92 L 11.8 -20.92 Q 11.8 -18.85 10.33 -17.39 Q 8.87 -15.92 6.8 -15.92 Q 4.73 -15.92 3.26 -17.39 Q 1.8 -18.85 1.8 -20.92 Q 1.8 -22.99 3.26 -24.46 Q 4.73 -25.92 6.8 -25.92 Q 8.87 -25.92 10.33 -24.46 Q 11.8 -22.99 11.8 -20.92" />
</svg>)SVG";

/// A mob `image` of `$petal:<id>` is drawn as petal <id> -- see MobConfig::image.
constexpr std::string_view kPetalArtMarker = "$petal:";

/// The palettes a `$sponge:` marker names, `;` between them
/// (`$sponge:<body>,<detail>;<body>,<detail>`), each handed back as a marker
/// of its own and in order. Anything else comes back alone. The first is the
/// picture wherever no entity stands behind it -- the gallery, a tooltip --
/// which is the colour flooooio draws a specimen in.
/// Get the artwork palettes.
/// Time O(items * bytes), space O(bytes + items) (amortized).
std::vector<std::string> artworkPalettes(const std::string& source) {
    static const std::string kMarker = "$sponge:";
    if (source.compare(0, kMarker.size(), kMarker) != 0) return {source};
    std::vector<std::string> out;
    std::size_t at = kMarker.size();
    for (;;) {
        const std::size_t end = source.find(';', at);
        out.push_back(kMarker + source.substr(at, end == std::string::npos ? end : end - at));
        if (end == std::string::npos) return out;
        at = end + 1;
    }
}

/// Expands a `$sponge:` palette marker -- its first palette -- into
/// `kSpongeArt`; any other string is returned unchanged. Mirrors the browser
/// build's resolveSpongeImage().
/// Resolve the artwork.
/// Time O(bytes), space O(bytes).
std::string resolveArtwork(const std::string& source) {
    static const std::string kMarker = "$sponge:";
    if (source.compare(0, kMarker.size(), kMarker) != 0) return source;
    const std::string palette = source.substr(0, source.find(';'));

    // `<body>,<detail>[,<id>]`. A missing id means no id attribute at all,
    // which is what the reference's template literal produces for it.
    std::string field[3];
    std::size_t at = kMarker.size();
    for (int i = 0; i < 3 && at <= palette.size(); ++i) {
        const std::size_t comma = palette.find(',', at);
        field[i] = palette.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (comma == std::string::npos) break;
        at = comma + 1;
    }

    const std::string token[3] = {"${idAttr}", "${bodyColor}", "${detailColor}"};
    const std::string value[3] = {field[2].empty() ? "" : " id=\"" + field[2] + "\"", field[0],
                                  field[1]};
    std::string out = kSpongeArt;
    for (int i = 0; i < 3; ++i)
        for (std::size_t found = out.find(token[i]); found != std::string::npos;
             found = out.find(token[i], found + value[i].size()))
            out.replace(found, token[i].size(), value[i]);
    return out;
}

/// The same `$sponge:` marker in a summon's palette: the body in
/// kPetBodyColor and the detail in its gardn outline, the first palette's id
/// kept. One picture however many palettes the wild mob has -- a summon is
/// yellow whichever sponge it is. Empty for any other artwork -- a document
/// is the picture it is, and only a palette marker says which of its colours
/// is the body.
/// Get the pet artwork.
/// Time O(bytes), space O(bytes).
std::string petArtwork(const std::string& source) {
    static const std::string kMarker = "$sponge:";
    if (source.compare(0, kMarker.size(), kMarker) != 0) return {};
    const std::string palette = source.substr(0, source.find(';'));
    // Check for a hexadecimal digit.
    // Callback time O(bytes), space O(bytes).
    const auto hex = [](std::uint32_t rgb) {
        char out[8];
        std::snprintf(out, sizeof out, "#%06x", static_cast<unsigned>(rgb & 0xFFFFFFu));
        return std::string(out);
    };
    std::string out = kMarker + hex(kPetBodyColor) + "," + hex(outlineOf(kPetBodyColor));
    const std::size_t detail = palette.find(',', kMarker.size());
    const std::size_t id = detail == std::string::npos ? detail : palette.find(',', detail + 1);
    if (id != std::string::npos) out += palette.substr(id);
    return out;
}

/// True when `source` declares artwork at all: an element other than the <svg>
/// wrapper, or one of the '$' procedural markers.
///
/// This is what separates "the browser draws nothing here either" from "we
/// could not build what this declares". Several petals and mobs ship a
/// literally empty document (`air`, `bush`, `garbage`, `leafbug`, `mantis`),
/// and the reference rasterises those to a blank canvas -- painting a disc for
/// them put a solid black blob on every `air` card in the shop, since their
/// declared colour is #000000. A document that declares real artwork and still
/// fails to build keeps the coloured stand-in instead, because the alternative
/// is an invisible petal. The `$` case is the residue of that rule: a marker
/// this loader does not recognise names artwork it cannot expand.
/// Check the declares artwork.
/// Time O(items), space O(1).
bool declaresArtwork(const std::string& source) {
    if (!source.empty() && source[0] == '$') return true;
    for (std::size_t i = 0; i + 1 < source.size(); ++i) {
        if (source[i] != '<') continue;
        std::size_t at = i + 1;
        if (source[at] == '/') ++at;
        // Comments, declarations and processing instructions are not artwork.
        if (at >= source.size() || !std::isalpha(static_cast<unsigned char>(source[at]))) continue;
        if (source.compare(at, 3, "svg") == 0) continue;
        return true;
    }
    return false;
}

/// Repaints a document flat, for a petal's `rarityFills`: every `fill` paint
/// becomes `fill` and every `stroke` paint `stroke`, whether written as an
/// attribute (`fill="#ffe869"`) or a style declaration (`fill:#ffe869`).
/// `none` and paint servers (`url(#g)`) are left as they are -- the first is a
/// side of a shape with no ink on it, the second is not one colour to swap.
/// `fill-opacity`, `stroke-width` and the rest are different names and are
/// never touched.
/// Repaint the artwork.
/// Time O(bytes^2 + bytes * items), space O(items + bytes) (amortized).
std::string repaintArtwork(const std::string& source, std::uint32_t fill, std::uint32_t stroke) {
    // Check for a hexadecimal digit.
    // Callback time O(bytes), space O(bytes).
    const auto hex = [](std::uint32_t rgb) {
        char out[8];
        std::snprintf(out, sizeof out, "#%06x", static_cast<unsigned>(rgb & 0xFFFFFFu));
        return std::string(out);
    };
    const std::string paint[2] = {hex(fill), hex(stroke)};
    const std::string name[2] = {"fill", "stroke"};
    // Identify the sprite boundary.
    // Callback time O(1), space O(1).
    const auto boundary = [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) || c == ';' || c == '"' || c == '\'';
    };

    std::string out;
    out.reserve(source.size());
    std::size_t at = 0;
    while (at < source.size()) {
        int which = -1;
        if (at > 0 && boundary(source[at - 1])) {
            for (int k = 0; k < 2; ++k)
                if (source.compare(at, name[k].size(), name[k]) == 0) which = k;
        }
        if (which < 0) {
            out.push_back(source[at++]);
            continue;
        }
        std::size_t cursor = at + name[which].size();
        while (cursor < source.size() && source[cursor] == ' ')
            ++cursor;
        const char op = cursor < source.size() ? source[cursor] : '\0';
        if (op != '=' && op != ':') {
            out.push_back(source[at++]);
            continue;
        }
        ++cursor;
        while (cursor < source.size() && source[cursor] == ' ')
            ++cursor;
        // An attribute's value runs to its closing quote; a declaration's to
        // the `;` or the quote that closes the style attribute around it.
        std::size_t begin = cursor;
        std::size_t end = cursor;
        if (op == '=') {
            const char quote = cursor < source.size() ? source[cursor] : '\0';
            if (quote != '"' && quote != '\'') {
                out.push_back(source[at++]);
                continue;
            }
            begin = cursor + 1;
            end = source.find(quote, begin);
            if (end == std::string::npos) end = source.size();
        } else {
            while (end < source.size() && source[end] != ';' && source[end] != '"' &&
                   source[end] != '\'')
                ++end;
            while (end > begin && source[end - 1] == ' ')
                --end;
        }
        const std::string value = source.substr(begin, end - begin);
        out.append(source, at, begin - at);
        out += value == "none" || value.rfind("url(", 0) == 0 ? value : paint[which];
        at = end;
    }
    return out;
}

/// The drawn radius a mob's picture is measured at, in pixels: a pixel is a
/// twenty-fourth of a radius, under a unit on a bestiary tile.
constexpr double kProbeRadius = 24.0;
/// How many radii the measurement reaches either side of the centre. The
/// widest picture in the roster -- a leech segment trailing the next one --
/// runs under three; art reaching further is measured to the edge.
constexpr double kProbeReach = 4.0;
/// Clock moments the measurement is taken at, all painted over one another:
/// enough to catch a wing at both ends of its beat (4.5 rad/s, ~1.4 s) and a
/// claw at both ends of florr's 0.63 s swing. Irregular steps so neither
/// period aliases onto them.
constexpr double kProbeTimes[] = {0.0, 0.17, 0.41, 0.58, 0.83, 1.07, 1.29, 1.52, 1.81, 2.14, 2.47, 2.9};
/// Alpha, of 255, a pixel needs to count as painted. An antialiased fringe
/// fainter than this is not part of the silhouette anyone sees.
constexpr std::uint8_t kProbeAlpha = 16;

/// The box a petal's coverage is measured in, in pixels -- a pixel is under a
/// percent of it -- and how many boxes wide the canvas is, so art that strokes
/// past its box is measured rather than cropped.
constexpr double kCoverageProbeBox = 128.0;
constexpr double kCoverageProbeReach = 2.0;

} // namespace

// Compile the art.
// Time O(strings * bytes), space O(bytes) (amortized).
std::shared_ptr<SvgDocument> SpriteCache::compileArt(const std::string& source,
                                                     const std::string& label) {
    auto document = std::make_shared<SvgDocument>(SvgDocument::fromString(source));
    if (document->empty()) {
        warnings_.push_back(label + ": artwork produced no geometry");
        return nullptr;
    }
    for (const std::string& w : document->warnings())
        warnings_.push_back(label + ": " + w);
    return document;
}

// Compile the sprite.
// Time O(strings * bytes + items), space O(bytes) (amortized).
void SpriteCache::compileSprite(const std::string& source, std::uint32_t colorRgba,
                                const std::string& label, Sprite& out) {
    out.color = rgbOf(colorRgba);
    if (source.empty()) {
        warnings_.push_back(label + ": no artwork, drawing a plain disc");
        return;
    }
    // A marker naming a painter is artwork the same way a document is:
    // resolved once, here, so a frame never compares a string to find out
    // how to draw a mob it has drawn a thousand times.
    out.art = mobArtFor(source);
    if (out.art != MobArt::None) {
        out.usable = true;
        return;
    }
    const std::string art = resolveArtwork(source);
    auto document = compileArt(art, label);
    if (!document) {
        out.blank = !declaresArtwork(art);
        return;
    }
    out.document = std::move(document);
    out.usable = true;
}

// Compile the mob.
// Time O(items * bytes + T), space O(bytes + items + S) (amortized).
void SpriteCache::compileMob(const ContentRegistry& content, std::size_t i) {
    mobs_[i] = Sprite{};
    // Compile the source artwork into a sprite.
    // Callback time O(strings * bytes + items), space O(bytes).
    const auto compile = [this](const std::string& source, std::uint32_t colorRgba,
                                const std::string& label,
                                Sprite& out) { compileSprite(source, colorRgba, label, out); };
    const MobConfig& config = content.mob(static_cast<std::uint16_t>(i));
    mobs_[i].volley = loadedVolley(content, static_cast<std::uint16_t>(i));
    // `$petal:<id>`: the mob is that petal's picture, drawn by the petal's
    // own sprite at the mob's tier -- so whatever the petal looks like at a
    // tier, repaint included, the mob does too, with nothing copied.
    if (config.image.compare(0, kPetalArtMarker.size(), kPetalArtMarker) == 0) {
        const std::string id = config.image.substr(kPetalArtMarker.size());
        const std::uint16_t petal = content.petalIndex(id);
        mobs_[i].color = rgbOf(config.colorRgba);
        if (petal >= petals_.size()) {
            warnings_.push_back("mob " + config.id + ": draws petal '" + id +
                                "', which does not exist; drawing a plain disc");
            return;
        }
        mobs_[i].petal = petal;
        mobs_[i].usable = petals_[petal].usable;
        return;
    }
    compile(config.image, config.colorRgba, "mob " + config.id, mobs_[i]);
    if (!mobs_[i].document) return;
    const std::string petArt = petArtwork(config.image);
    if (!petArt.empty()) {
        mobs_[i].petDocument = compileArt(resolveArtwork(petArt), "mob " + config.id + " (pet)");
    }
    const std::vector<std::string> palettes = artworkPalettes(config.image);
    if (palettes.size() < 2) return;
    mobs_[i].palettes.push_back(mobs_[i].document);
    for (std::size_t p = 1; p < palettes.size(); ++p) {
        auto document = compileArt(resolveArtwork(palettes[p]),
                                   "mob " + config.id + " (palette " + std::to_string(p) + ")");
        // A palette that will not build wears the first one's colours,
        // rather than leaving a hole in the netId rotation.
        mobs_[i].palettes.push_back(document ? std::move(document) : mobs_[i].document);
    }
}

// Compile the petal.
// Time O(items * bytes + T), space O(bytes + S).
void SpriteCache::compilePetal(const ContentRegistry& content, std::size_t i) {
    petals_[i] = Sprite{};
    petalRepaints_[i].clear();
    petalCoverage_[i] = 0.0;
    const PetalConfig& config = content.petal(static_cast<std::uint16_t>(i));
    compileSprite(config.image, config.colorRgba, "petal " + config.id, petals_[i]);
    // One more document per tier that repaints the art. Only a document
    // can be repainted: a painter or a failed compile keeps its base.
    if (!petals_[i].document) return;
    for (const PetalConfig::RarityFill& fill : config.rarityFills) {
        const std::uint32_t rgb = rgbOf(fill.fillRgba);
        Sprite repainted;
        compileSprite(repaintArtwork(resolveArtwork(config.image), rgb, outlineOf(rgb)),
                      config.colorRgba, "petal " + config.id + " (" + rarityName(fill.from) + ")",
                      repainted);
        if (repainted.document) petalRepaints_[i].push_back({fill.from, std::move(repainted)});
    }
}

// Refresh the petal.
// Time O(petals + items + T), space O(petals + items + S) (including compilePetal()).
void SpriteCache::refreshPetal(const ContentRegistry& content, std::uint16_t index) {
    if (index >= content.petalCount()) return;
    if (petals_.size() < content.petalCount()) {
        petals_.resize(content.petalCount());
        petalRepaints_.resize(content.petalCount());
        petalCoverage_.resize(content.petalCount(), 0.0);
    }
    compilePetal(content, index);
}

// Refresh the mob.
// Time O(mobs + items + T), space O(mobs + items + S) (including compileMob()).
void SpriteCache::refreshMob(const ContentRegistry& content, std::uint16_t index) {
    if (index >= content.mobCount()) return;
    if (mobs_.size() < content.mobCount()) {
        mobs_.resize(content.mobCount());
        mobPictureBounds_.resize(content.mobCount());
    }
    compileMob(content, index);
    mobPictureBounds_[index] = PictureBounds{};
}

// Build the sprite cache.
// Time O(n + T), space O(n + S) (including compilePetal() and compileMob()).
bool SpriteCache::build(const ContentRegistry& content, const std::string& dataDir) {
    warnings_.clear();
    dataDir_ = dataDir;
    tileArt_.clear();
    mobs_.assign(content.mobCount(), Sprite{});
    mobPictureBounds_.assign(content.mobCount(), PictureBounds{});
    petals_.assign(content.petalCount(), Sprite{});
    petalCoverage_.assign(content.petalCount(), 0.0);

    // Petals first: a mob drawn as a petal is only as drawable as that petal.
    petalRepaints_.assign(petals_.size(), {});
    for (std::size_t i = 0; i < petals_.size(); ++i)
        compilePetal(content, i);

    for (std::size_t i = 0; i < mobs_.size(); ++i)
        compileMob(content, i);

    return !mobs_.empty() && !petals_.empty();
}

// Check the mob drawable.
// Time O(1), space O(1).
bool SpriteCache::mobDrawable(std::uint16_t index) const {
    return index < mobs_.size() && mobs_[index].usable;
}

// Check the petal drawable.
// Time O(1), space O(1).
bool SpriteCache::petalDrawable(std::uint16_t index) const {
    return index < petals_.size() && petals_[index].usable;
}

// Get the tile art.
// Time O(bytes), space O(bytes) (expected, amortized).
const SvgDocument* SpriteCache::tileArt(const std::string& file) const {
    // Tile artwork is staged FLAT: the build copies maps/tiles/*.svg into the
    // data directory beside the maps, so a tileset's `tiles/grass_c_0.svg`
    // arrives here as the bare name the map reader stripped it to. Nothing
    // here composes a name -- which picture a cell wears was decided by the
    // author's terrain brush and is in the map file.
    const auto found = tileArt_.find(file);
    if (found != tileArt_.end()) return found->second.get();

    // A name that will not load is remembered as a null document, which is
    // what makes the warning fire exactly once however many cells ask for it.
    // A map naming art nobody has drawn yet is a content gap, not a crash: the
    // cell draws nothing and the black underneath shows.
    if (file.empty()) {
        tileArt_.emplace(file, nullptr);
        return nullptr;
    }
    auto document = std::make_shared<SvgDocument>(SvgDocument::fromFile(dataDir_ + "/" + file));
    if (document->empty()) {
        warnings_.push_back("tile " + file + ": unreadable, drawing nothing");
        document.reset();
    }
    return tileArt_.emplace(file, std::move(document)).first->second.get();
}

// Render the sprite cache.
// Time O(n^2), space O(bytes).
void SpriteCache::draw(Canvas& canvas, const Sprite& sprite, double x, double y, double diameter,
                       double rotation, double timeSeconds, bool mirrored, double worldRadius,
                       Vec2 gaze, const MobMotion* motion) const {
    if (diameter <= 0.5) return; // sub-pixel; not worth the transform

    if (sprite.art != MobArt::None) {
        // The painter works in world units around the origin, so the transform
        // that fits it into `diameter` is the one a document gets from its
        // viewBox -- with the crucial difference that the geometry is generated
        // at the mob's true size first and only then scaled to the screen.
        const double radius = worldRadius > 0.0 ? worldRadius : diameter * 0.5;
        canvas.save();
        canvas.translate(static_cast<float>(x), static_cast<float>(y));
        if (rotation != 0.0) canvas.rotate(static_cast<float>(rotation));
        if (mirrored) canvas.scale(-1.0f, 1.0f);
        const double fit = (diameter * 0.5) / radius;
        canvas.scale(static_cast<float>(fit), static_cast<float>(fit));
        MobArtAttributes attr;
        attr.radius = radius;
        attr.animation = timeSeconds * kMobWalkRadiansPerSecond;
        attr.baseColor = sprite.color;
        attr.gaze = gaze;
        if (motion) {
            attr.clockMs = motion->clockMs;
            attr.distance = motion->distance;
            attr.speed = motion->speed;
            attr.aggro = motion->aggro;
            attr.aggroMs = motion->aggroMs;
            attr.seed = motion->seed;
            attr.health = motion->health;
            attr.inWorld = true;
            attr.pet = motion->pet;
        } else {
            attr.clockMs = timeSeconds * 1000.0;
        }
        paintMobArt(canvas, sprite.art, attr);
        canvas.restore();
        return;
    }

    if (!sprite.usable) {
        // A document that declares nothing draws nothing, exactly as the
        // reference's blank rasterised canvas does.
        if (!sprite.blank) ui::disc(canvas, {x, y}, diameter * 0.5, sprite.color);
        return;
    }

    const SvgDocument* document = sprite.document.get();
    if (motion && motion->pet && sprite.petDocument) {
        document = sprite.petDocument.get();
    } else if (motion && !sprite.palettes.empty()) {
        // flooooio's `id % 3`: the entity's own id picks its colour, so a
        // sponge keeps one for its whole life and neighbours differ.
        document = sprite.palettes[motion->seed % sprite.palettes.size()].get();
    }
    canvas.save();
    canvas.translate(static_cast<float>(x), static_cast<float>(y));
    if (rotation != 0.0) canvas.rotate(static_cast<float>(rotation));
    if (mirrored) canvas.scale(-1.0f, 1.0f);
    // renderFitted maps the document's viewBox into the target box. Scaling by
    // width() instead is what made the artwork render at wildly wrong sizes --
    // these documents declare width="32" while drawing in a viewBox many times
    // that, and the two are unrelated.
    document->renderFitted(canvas, static_cast<float>(-diameter * 0.5),
                           static_cast<float>(-diameter * 0.5), static_cast<float>(diameter),
                           static_cast<float>(diameter), static_cast<float>(timeSeconds));
    canvas.restore();
}

// Get the petal sprite.
// Time O(items), space O(1).
const SpriteCache::Sprite& SpriteCache::petalSprite(std::uint16_t index, Rarity rarity) const {
    // The highest repaint at or below this tier; they are stored ascending.
    const Sprite* sprite = &petals_[index];
    for (const PetalRepaint& repaint : petalRepaints_[index]) {
        if (repaint.from <= rarity) sprite = &repaint.sprite;
    }
    return *sprite;
}

// Get the mob sprite.
// Time O(items), space O(1).
const SpriteCache::Sprite& SpriteCache::mobSprite(std::uint16_t index, Rarity rarity) const {
    const Sprite& sprite = mobs_[index];
    return sprite.petal ? petalSprite(*sprite.petal, rarity) : sprite;
}

// Render the mob.
// Time O(T), space O(S) (including drawMobSprite()).
void SpriteCache::drawMob(Canvas& canvas, std::uint16_t index, Rarity rarity, double x, double y,
                          double diameter, double rotation, double timeSeconds, bool mirrored,
                          double worldRadius, Vec2 gaze, const MobMotion* motion) const {
    if (index >= mobs_.size()) return;
    drawMobSprite(canvas, index, rarity, x, y, diameter, rotation, timeSeconds, mirrored, worldRadius,
                  gaze, motion);
}

// Get the loaded volley.
// Time O(bytes), space O(bytes).
std::optional<SpriteCache::Sprite::LoadedVolley>
SpriteCache::loadedVolley(const ContentRegistry& content, std::uint16_t index) {
    const MobConfig& config = content.mob(index);
    if (!config.stingerShooter || !config.projectile.present || config.hideRotation)
        return std::nullopt;
    const MobArt art = mobArtFor(config.image);
    if (art == MobArt::Hornet || art == MobArt::Wasp) return std::nullopt;
    const std::uint16_t ammo = config.projectile.ammoPetalIndex;
    if (ammo >= content.petalCount()) return std::nullopt;
    // The numbers drawLoadedSting draws a loaded volley by: each shot the
    // calibre fireVolley gives it, drawn twice that times the ammunition's
    // art scale, its centre the muzzle distance out along its own bearing.
    // In the world they are taken off the hitbox; a picture is drawn by its
    // body, which is the hitbox times the mob's visual_scale.
    const double hitbox = content.mobStats(index, Rarity::Common).radius;
    if (!(hitbox > 0.0)) return std::nullopt;
    const double body = hitbox * (config.visualScale > 0 ? config.visualScale : 1.0);
    const PetalConfig& petal = content.petal(ammo);
    const double artScale = (petal.visualScale > 0 ? petal.visualScale : 1.0) *
                            (petal.worldScale > 0 ? petal.worldScale : 1.0);
    const double shot =
        mobShotRadius(content.petalStats(ammo, Rarity::Common).size, mobShotOwnerScale(hitbox));
    Sprite::LoadedVolley volley;
    volley.ammo = ammo;
    volley.count = std::max(1, config.projectile.count);
    volley.spacing = config.projectile.shotSpacing(volley.count);
    volley.length = 2.0 * shot * artScale / body;
    volley.muzzle = stingerMuzzleDistance(hitbox, shot) / body;
    return volley;
}

// Render the loaded volley.
// Time O(items + T), space O(S) (including drawPetal()).
void SpriteCache::drawLoadedVolley(Canvas& canvas, const Sprite::LoadedVolley& volley, Rarity rarity,
                                   double x, double y, double radius, double rotation, bool mirrored,
                                   double timeSeconds) const {
    // Facing +X, so the tail is along -X -- along +X once mirrored.
    const double tail = mirrored ? rotation : rotation + kPi;
    for (int i = 0; i < volley.count; ++i) {
        const double bearing = tail + (i - (volley.count - 1) * 0.5) * volley.spacing;
        drawPetal(canvas, volley.ammo, rarity, x + std::cos(bearing) * volley.muzzle * radius,
                  y + std::sin(bearing) * volley.muzzle * radius, volley.length * radius, bearing,
                  timeSeconds);
    }
}

// Render the mob sprite.
// Time O(T), space O(S) (including draw calls).
void SpriteCache::drawMobSprite(Canvas& canvas, std::uint16_t index, Rarity rarity, double x, double y,
                                double diameter, double rotation, double timeSeconds, bool mirrored,
                                double worldRadius, Vec2 gaze, const MobMotion* motion) const {
    // A picture (no motion: nothing in the world behind it) wears the loaded
    // volley under its body, in the ammunition's own artwork.
    if (motion == nullptr && mobs_[index].volley && diameter > 0.5) {
        drawLoadedVolley(canvas, *mobs_[index].volley, rarity, x, y, diameter * 0.5, rotation, mirrored,
                         timeSeconds);
    }
    if (motion != nullptr && !rendererDrawn(mobs_[index].art) &&
        drawMobBaked(canvas, index, rarity, x, y, diameter, rotation, mirrored, worldRadius, gaze,
                     *motion)) {
        return;
    }
    if (rendererDrawn(mobs_[index].art) && rendererPainter_) {
        if (diameter <= 0.5) return;
        canvas.save();
        canvas.translate(static_cast<float>(x), static_cast<float>(y));
        if (rotation != 0.0) canvas.rotate(static_cast<float>(rotation));
        if (mirrored) canvas.scale(-1.0f, 1.0f);
        rendererPainter_(canvas, index, rarity, diameter * 0.5, timeSeconds);
        canvas.restore();
        return;
    }
    draw(canvas, mobSprite(index, rarity), x, y, diameter, rotation, timeSeconds, mirrored, worldRadius,
         gaze, motion);
}

// Render the mob baked.
// Time O(1), space O(1).
bool SpriteCache::drawMobBaked(Canvas& canvas, std::uint16_t index, Rarity rarity, double x, double y,
                               double diameter, double rotation, bool mirrored, double worldRadius,
                               Vec2 gaze, const MobMotion& motion) const {
#ifndef __EMSCRIPTEN__
    (void)canvas;
    (void)index;
    (void)rarity;
    (void)x;
    (void)y;
    (void)diameter;
    (void)rotation;
    (void)mirrored;
    (void)worldRadius;
    (void)gaze;
    (void)motion;
    return false;
#else
    if (diameter <= 0.5 || canvas.colorTint().a != 0) return false;
    const Sprite& sprite = mobSprite(index, rarity);
    const SvgDocument* document = nullptr;
    if (sprite.art == MobArt::None) {
        if (!sprite.usable) return false;
        document = sprite.document.get();
        if (motion.pet && sprite.petDocument) {
            document = sprite.petDocument.get();
        } else if (!sprite.palettes.empty()) {
            document = sprite.palettes[motion.seed % sprite.palettes.size()].get();
        }
        if (document == nullptr) return false;
    }
    // A still document is the same picture whatever size the crowd is, so it
    // is always baked. Anything that moves is baked only when it is small.
    const bool still = document != nullptr && !document->animated();
    if (!still) {
        const std::array<float, 6> m = canvas.currentTransform();
        const double device = diameter * std::max(std::hypot(m[0], m[1]), std::hypot(m[2], m[3]));
        if (!(mobBakeBelow_ > 0.0) || device > mobBakeBelow_) return false;
    }

    // How far past its body the picture reaches -- legs, wings, a sting --
    // from the measured bounds, any way round, so the bake can turn.
    const PictureBounds& bounds = pictureBounds(index, worldRadius);
    double reach = 1.0;
    for (const double bx : {bounds.minX, bounds.maxX}) {
        for (const double by : {bounds.minY, bounds.maxY})
            reach = std::max(reach, std::hypot(bx, by));
    }
    reach = std::min(reach * 1.08, 4.0);
    const double half = diameter * 0.5 * reach;

    // The still pose: clocks at rest, the stride stopped, the eye looking one
    // of eight ways, a few looks per seed, health in quarters.
    MobMotion pose;
    // A palette is picked by seed, so the still one keeps the live one's.
    pose.seed = !sprite.palettes.empty()
                    ? static_cast<std::uint32_t>(motion.seed % sprite.palettes.size())
                    : (motion.seed & 7u);
    pose.health = std::round(std::clamp(motion.health, 0.0, 1.0) * 4.0) / 4.0;
    pose.pet = motion.pet;
    const int gazeBucket = static_cast<int>(std::lround(std::atan2(gaze.y, gaze.x) / (kPi / 4.0))) & 7;
    const Vec2 gazeShown = Vec2::fromAngle(gazeBucket * (kPi / 4.0), std::hypot(gaze.x, gaze.y));
    const double radiusUsed = worldRadius > 0.0 ? worldRadius : diameter * 0.5;

    std::uint64_t variant = static_cast<std::uint64_t>(index);
    variant = variant * 1000003u + static_cast<std::uint64_t>(rarity);
    variant = variant * 1000003u + static_cast<std::uint64_t>(std::llround(radiusUsed * 4.0));
    variant = variant * 1000003u + (still ? 0u : pose.seed);
    variant = variant * 1000003u + static_cast<std::uint64_t>(std::lround(pose.health * 4.0));
    variant = variant * 1000003u + static_cast<std::uint64_t>(gazeBucket);
    variant = variant * 2u + (pose.pet ? 1u : 0u);
    variant = variant * 1000003u + reinterpret_cast<std::uintptr_t>(document);

    canvas.save();
    canvas.translate(static_cast<float>(x), static_cast<float>(y));
    if (rotation != 0.0) canvas.rotate(static_cast<float>(rotation));
    if (mirrored) canvas.scale(-1.0f, 1.0f);
    const bool drawn = drawCachedSprite(
        // Render the artwork into the cache.
        // Callback time O(1), space O(1).
        canvas, &mobs_, variant, -half, -half, half * 2.0, half * 2.0, [&](Canvas& bitmap) {
            draw(bitmap, sprite, half, half, diameter, 0.0, 0.0, false, worldRadius, gazeShown, &pose);
        });
    canvas.restore();
    return drawn;
#endif
}

// Get the picture bounds.
// Time O(rows * columns + T), space O(S) (including drawMobSprite()).
const SpriteCache::PictureBounds& SpriteCache::pictureBounds(std::uint16_t index,
                                                             double worldRadius) const {
    PictureBounds& bounds = mobPictureBounds_[index];
    if (bounds.measured) return bounds;
    bounds.measured = true;

    // Drawn exactly as drawMobPicture will draw it -- no motion, at the
    // tile's tilt -- so what is measured is the picture, not the creature in
    // the world, and the turned picture is the one that is fitted and centred.
    const int side = static_cast<int>(std::ceil(2.0 * kProbeReach * kProbeRadius));
    const double centre = side * 0.5;
    Canvas probe = Canvas::createVirtual(side, side);
    for (const double t : kProbeTimes) {
        drawMobSprite(probe, index, Rarity::Common, centre, centre, kProbeRadius * 2.0,
                      mobPictureTilt(index), t, false, worldRadius);
    }
    const std::vector<std::uint8_t> rgba = probe.getImageData(0, 0, side, side);
    if (rgba.size() != static_cast<std::size_t>(side) * side * 4) return bounds;

    int minX = side, minY = side, maxX = -1, maxY = -1;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            if (rgba[(static_cast<std::size_t>(y) * side + x) * 4 + 3] < kProbeAlpha) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxX < 0) return bounds;
    bounds.minX = (minX - centre) / kProbeRadius;
    bounds.maxX = (maxX + 1 - centre) / kProbeRadius;
    bounds.minY = (minY - centre) / kProbeRadius;
    bounds.maxY = (maxY + 1 - centre) / kProbeRadius;
    return bounds;
}

// Render the mob picture.
// Time O(T), space O(S) (including pictureBounds() and drawMobSprite()).
void SpriteCache::drawMobPicture(Canvas& canvas, std::uint16_t index, Rarity rarity, double x, double y,
                                 double box, double diameter, double timeSeconds,
                                 double worldRadius) const {
    if (index >= mobs_.size() || index >= mobPictureBounds_.size()) return;
    // Measured on the common tier's art: a repaint changes colours, never the
    // outline.
    const PictureBounds& bounds = pictureBounds(index, worldRadius);
    double radius = diameter * 0.5;
    const double reach = std::max(bounds.maxX - bounds.minX, bounds.maxY - bounds.minY) * radius;
    if (reach > box) radius *= box / reach;
    drawMobSprite(canvas, index, rarity, x - (bounds.minX + bounds.maxX) * 0.5 * radius,
                  y - (bounds.minY + bounds.maxY) * 0.5 * radius, radius * 2.0, mobPictureTilt(index),
                  timeSeconds, false, worldRadius);
}

// Get the mob picture tilt.
// Time O(1), space O(1).
double SpriteCache::mobPictureTilt(std::uint16_t index) const {
    if (index >= mobs_.size()) return 0.0;
    // A `$petal:` mob carries no painter of its own: it is the petal's document.
    // A flower stands upright, and a garbage pile was an upright SVG.
    const MobArt art = mobs_[index].art;
    return art != MobArt::None && !rendererDrawn(art) ? kMobPictureTilt : 0.0;
}

// Get the mob picture span.
// Time O(T), space O(S) (including pictureBounds()).
double SpriteCache::mobPictureSpan(std::uint16_t index, double worldRadius) const {
    if (index >= mobs_.size() || index >= mobPictureBounds_.size()) return 2.0;
    const PictureBounds& bounds = pictureBounds(index, worldRadius);
    return std::max(bounds.maxX - bounds.minX, bounds.maxY - bounds.minY);
}

// Get the mob art.
// Time O(1), space O(1).
MobArt SpriteCache::mobArt(std::uint16_t index) const {
    return index < mobs_.size() ? mobs_[index].art : MobArt::None;
}

// Check the petal animated.
// Time O(1), space O(1).
bool SpriteCache::petalAnimated(std::uint16_t index) const {
    if (index >= petals_.size()) return false;
    const Sprite& sprite = petals_[index];
    // No document means procedural or blank art, neither of which a caller may
    // bake blind: reported as animated so they take the long way.
    if (!sprite.usable || !sprite.document) return true;
    return sprite.document->animated();
}

// Get the petal coverage.
// Time O(n^2), space O(bytes).
double SpriteCache::petalCoverage(std::uint16_t index) const {
    if (index >= petals_.size() || index >= petalCoverage_.size()) return 1.0;
    double& coverage = petalCoverage_[index];
    if (coverage > 0.0) return coverage;
    coverage = 1.0;
    const Sprite& sprite = petals_[index];
    if (!sprite.usable || !sprite.document) return coverage;

    const int side = static_cast<int>(std::ceil(kCoverageProbeReach * kCoverageProbeBox));
    const double centre = side * 0.5;
    Canvas probe = Canvas::createVirtual(side, side);
    // A still document is the same picture at every moment; one draw is it.
    for (const double t : kProbeTimes) {
        draw(probe, sprite, centre, centre, kCoverageProbeBox, 0.0, t, false, 0.0);
        if (!sprite.document->animated()) break;
    }
    const std::vector<std::uint8_t> rgba = probe.getImageData(0, 0, side, side);
    if (rgba.size() != static_cast<std::size_t>(side) * side * 4) return coverage;

    int minX = side, minY = side, maxX = -1, maxY = -1;
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            if (rgba[(static_cast<std::size_t>(y) * side + x) * 4 + 3] < kProbeAlpha) continue;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
        }
    }
    if (maxX < 0) return coverage;
    coverage = std::max(maxX + 1 - minX, maxY + 1 - minY) / kCoverageProbeBox;
    return coverage;
}

// Get the petal origin.
// Time O(1), space O(1).
Vec2 SpriteCache::petalOrigin(std::uint16_t index) const {
    if (index >= petals_.size()) return {};
    const Sprite& sprite = petals_[index];
    if (!sprite.usable || !sprite.document) return {};
    const SvgDocument& doc = *sprite.document;
    // 'meet' scales the LONGER side of the viewBox to the box and centres the
    // other, so one factor serves both axes.
    const double side = std::max(doc.viewBoxWidth(), doc.viewBoxHeight());
    if (side <= 0.0) return {};
    return {-(doc.viewBoxX() + doc.viewBoxWidth() * 0.5) / side,
            -(doc.viewBoxY() + doc.viewBoxHeight() * 0.5) / side};
}

// Render the petal.
// Time O(n^2), space O(bytes).
void SpriteCache::drawPetal(Canvas& canvas, std::uint16_t index, Rarity rarity, double x, double y,
                            double diameter, double rotation, double timeSeconds,
                            const MobMotion* motion) const {
    if (index >= petals_.size()) return;
    draw(canvas, petalSprite(index, rarity), x, y, diameter, rotation, timeSeconds, false, 0.0,
         {1.0, 0.0}, motion);
}

} // namespace flix

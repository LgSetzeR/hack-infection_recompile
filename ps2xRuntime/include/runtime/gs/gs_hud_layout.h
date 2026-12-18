#pragma once

#include <cstdint>
#include <vector>

// Widescreen HUD: when a game override widens the 3D view (PS2X_WIDESCREEN), the 2D HUD
// would stretch with the picture. This rewrites the X of HUD vertices inside each GIF
// packet, on a copy, before the GS front end and paraLLEl-GS read it, so the HUD keeps
// its 4:3 proportions. PS2X_WIDESCREEN_HUD picks the layout: centred (default), "edges"
// (pinned to the sides of the screen) or "stretch" (unchanged). Only frames with a 3D
// scene are widened: a 2D screen (menu, map, movie) is left as drawn and shown at 4:3.
namespace ps2x::hud
{
    // How a game's HUD is told apart from the rest; set by its override.
    struct Rule
    {
        uint8_t pathMask = 1u << 2;   // GIF paths that can carry HUD (bit n = PATH n)
        uint8_t scenePathMask = 0x3u; // paths of the 3D scene (0 = XGKICK straight from VU1)
        uint32_t minZ = 0xFFFFu;      // every HUD vertex has at least this Z
        uint32_t minTextureBase = 0;  // HUD textures sit at or above this TBP0 (frame buffers below)
        bool untexturedHud = true;    // untextured primitives can be HUD
        bool flatHud = false;         // HUD keeps one depth: a piece whose Z varies is a 3D model drawn on a HUD path
        // The edges layout moves each piece of HUD (the vertices between two PRIM writes) whole to
        // the left side when its middle is left of edgeSplit, else to the right side. A piece at
        // least panelWidth wide is a menu panel: then everything is centred for a few vsyncs.
        // Fractions of the frame width.
        float edgeSplit = 0.5f;
        float panelWidth = 0.55f;
    };

    // GS registers the walker needs, as they are when a packet starts.
    struct GsState
    {
        bool primCtxt = false;
        bool prmodeCtxt = false;
        bool prmodeCont = true;
        bool primTme = false;
        bool prmodeTme = false;
        uint16_t ofx[2] = {0, 0};      // XYOFFSET OFX, 12.4
        uint16_t ofy[2] = {0, 0};      // XYOFFSET OFY, 12.4
        uint32_t fbp[2] = {0, 0};      // FRAME FBP
        uint32_t tbp[2] = {0, 0};      // TEX0 TBP0
        uint32_t width[2] = {640, 640}; // FRAME FBW * 64
        uint16_t scissor[2][4] = {{0, 2047, 0, 2047}, {0, 2047, 0, 2047}}; // SCISSOR x0 x1 y0 y1, window pixels
        uint64_t tick = 0;              // vsync count, for PS2X_WIDESCREEN_HUD_TRACE
    };

    // factor: HUD width / picture width, 0.75 for 16:9. Reads PS2X_WIDESCREEN_HUD.
    void enable(float factor, const Rule &rule);
    bool active();

    // At a display swap: whether the frame now shown had a 3D scene in the last few vsyncs.
    void noteSwap(uint32_t displayFbp, uint64_t tick);
    // True while the frame shown is a 2D screen: the presenter shows it at 4:3 with bars.
    bool pillarbox();
    // LOCAL PATCH: while set, the game shows a 2D screen (that may also draw some 3D): laid out as PS2X_WIDESCREEN_2D
    // says (default: shown wide, background stretched, UI kept in proportion; "pillarbox": 4:3 between bars; "stretch").
    void forceNarrow(bool narrow);
    // LOCAL PATCH: the game shows a screen that is all interface (.hack's desktop, The World login), and
    // flatPicture(): the picture shown has no 3D scene (such a screen, or a 2D screen with nothing 3D drawn lately):
    // the window's post effects treat all of it as HUD (no glow, rays, occlusion, depth of field or FXAA on it).
    void flatScreen(bool flat);
    bool flatPicture();
    // LOCAL PATCH: the 2D screen is .hack's desktop: its left column, page title and taskbar go to the left edge and
    // everything else (the windows and what they hold) stays one 4:3 block in the middle.
    void desktopLayout(bool desktop);
    // LOCAL PATCH: the 2D screen is The World's login: its copyright line stays together in the middle.
    void loginLayout(bool login);
    // LOCAL PATCH: a movie frame was decoded at this vsync: movies stay 4:3 between bars.
    void noteMovieFrame(uint64_t tick);
    // LOCAL PATCH: a screen laid out as one 4:3 block (the name entry, drawn by desktop.prg) ran at this vsync: while it
    // is up every piece of UI is centred together, without the desktop's icon column (the cursor feather passing over
    // the left letters went to the screen edge while the letters stayed in the middle).
    void noteCentredScreen(uint64_t tick);

    // LOCAL PATCH: HUD mask for the window's post effects (depth of field and ambient occlusion must not touch the HUD,
    // which writes no depth). The game's rule (also at 4:3), then every packet is checked while the window wants the
    // mask; at each display swap the HUD pieces drawn into the buffer shown become a coarse mask (cells of 4 x 4 pixels).
    void setMaskRule(const Rule &rule);
    void setMaskWanted(bool wanted);
    bool maskWanted();
    void collectMask(uint8_t path, const uint8_t *data, uint32_t sizeBytes, const GsState &state);
    // The latest mask (1 byte per cell, 1 = HUD) when it changed since `serial`.
    bool takeMask(uint32_t &serial, std::vector<uint8_t> &out, uint32_t &width, uint32_t &height);

    // Returns data itself, or `scratch` holding a copy with the HUD squeezed.
    const uint8_t *apply(uint8_t path, const uint8_t *data, uint32_t sizeBytes, const GsState &state,
                         std::vector<uint8_t> &scratch);
}

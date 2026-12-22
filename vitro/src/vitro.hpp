#pragma once

#define WLR_USE_UNSTABLE

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <hyprland/src/render/Texture.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/helpers/DeformableMesh.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <drm_fourcc.h>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <hyprland/src/helpers/signal/Signal.hpp>

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "pose.hpp"

inline HANDLE VITRO_HANDLE = nullptr;

// Diagnostics on stderr, enabled by running Hyprland with VITRO_DEBUG=1 in its environment.
#define VDBG(...)                                                                                                                                                  \
    do {                                                                                                                                                           \
        static const bool on_ = getenv("VITRO_DEBUG") != nullptr;                                                                                                  \
        if (on_)                                                                                                                                                   \
            fprintf(stderr, "[vitro] " __VA_ARGS__);                                                                                                               \
    } while (0)

struct lua_State;

namespace Render {
    class CRenderContext;
}

namespace vitro {

    using Clock = std::chrono::steady_clock;

    struct SConfig {
        SP<Config::Values::CBoolValue>  dragTilt;
        SP<Config::Values::CFloatValue> dragOpacity;
        SP<Config::Values::CStringValue> boxStyle;
        SP<Config::Values::CIntValue>   boxWidth;
        SP<Config::Values::CIntValue>   boxPeekWidth;
        SP<Config::Values::CFloatValue> dragTiltMax;
        SP<Config::Values::CFloatValue> perspective;
        SP<Config::Values::CFloatValue> parkAngle;
        SP<Config::Values::CFloatValue> parkScale;
        SP<Config::Values::CFloatValue> parkDepth;
        SP<Config::Values::CIntValue>   parkMargin;
        SP<Config::Values::CBoolValue>  parkFloat;
        SP<Config::Values::CIntValue>   duration;
        SP<Config::Values::CBoolValue>  debugLog;
        SP<Config::Values::CBoolValue>  profile;
        SP<Config::Values::CIntValue>   keepWarm;
        SP<Config::Values::CStringValue> switcherHideLayers;
        SP<Config::Values::CStringValue> overviewHideLayers;
        SP<Config::Values::CBoolValue>  showHints;
        SP<Config::Values::CFloatValue> gestureDistance;
        SP<Config::Values::CFloatValue> gestureStep;
        SP<Config::Values::CBoolValue>  gestureInvert;
        SP<Config::Values::CFloatValue> widgetDepth;
        SP<Config::Values::CBoolValue>  widgetDecorations;
        SP<Config::Values::CBoolValue>  switcher;
        SP<Config::Values::CIntValue>   switcherDelay;
        SP<Config::Values::CStringValue> switcherStyle;
        SP<Config::Values::CStringValue> switcherDarkness;
        SP<Config::Values::CBoolValue>  switcherSettings;
    };

    inline SConfig g_config;

    // Every option the settings panel can change. A choice made there is saved to $XDG_STATE_HOME/vitro/settings.conf, loaded at
    // init and wins over the Lua config for that key until reset_settings() removes the file.
    struct SSettings {
        std::map<std::string, std::string> kv; // option key -> stored value
    };
    inline SSettings g_settings;
    // The animation-speed factor of the panel's "Speed" row (slow 1.7, normal 1, fast 0.6); durations are multiplied by it.
    inline double g_speedK = 1.0;

    // One row of the panel: a segmented control, or a stepper (previous, the value, next) when the list is long.
    struct SPRow {
        const char* label;
        const char* letter; // the letter that cycles it with Alt held (or nullptr); the row's position digit always works
        const char* opt;    // the option it sets
        bool        step;
        int         n;
        const char* seg[13];
        const char* value[13]; // the stored value of each segment
    };
    struct SPPage {
        const char* title;
        int         n;
        SPRow       rows[7];
    };
    inline constexpr int PANEL_PAGES = 6;
    extern const SPPage  PANEL[PANEL_PAGES];
    // Where the segments sit inside the panel, in logical px, measured with the panel's own font.
    struct SPanelGeo {
        double w = 0, h = 0;
        double trackH = 0, labelW = 0, chip = 0, pad = 0;
        double tabY = 0, tabH = 0, tabX[PANEL_PAGES + 1] = {};
        struct SRowG {
            double y = 0;          // top of the row's track
            double x[14] = {};     // zone i spans x[i] .. x[i + 1]
            int    zones = 0;
        } row[7];
    };

    // The effective values: the panel's choice when there is one, the Lua config otherwise.
    std::string effSwitcherStyle();
    std::string effSwitcherDarkness();
    std::string effBoxStyle();
    bool        effTopEdgeWidget();
    int         effSwitcherDelay();
    int         effDragEffect();
    std::string optStr(const char* key);
    double      optNum(const char* key);
    bool        optBool(const char* key);
    void        registerOptions(HANDLE handle);
    void        loadSettings();

    // VITRO_SLOWMO=N stretches widget transitions by N, so a screenshot can land mid-motion in the lab.
    inline double slowmo() {
        static const double s = [] {
            const char* e = getenv("VITRO_SLOWMO");
            return e ? std::max(1.0, atof(e)) : 1.0;
        }();
        return s * g_speedK;
    }

    // Ease-out animation of one number. Instant when animations are off.
    struct SAnim {
        double          v = 0, from = 0, to = 0;
        Clock::time_point t0;
        double          durMs   = 0;
        bool            running = false;
        bool            fresh   = false; // set() ran and no frame has been drawn since: the clock starts with the first frame
        double          startVel = 0;    // units per second towards the target the motion must begin with (a released swipe), 0: plain ease-out

        void            set(double target, double dur, bool instant);
        bool            step(Clock::time_point now); // true while still running
    };

    // Damped spring, used for the drag tilt.
    struct SSpring {
        double v = 0, vel = 0, target = 0;
        void   step(double dt, double stiffness, double damping);
        bool   settled(double eps = 0.02) const;
    };

    // A pose of the overview: where a window sits in the glass view.
    struct SOvPose {
        Vec2   centre;
        double scale = 1, yaw = 0, z = 0, alpha = 1;
    };

    // Highlight effects (highlight.cpp): the look of the selection in the switcher and the overview.
    enum HlFx { FX_OUTLINE, FX_GLOW, FX_CORNERS, FX_UNDERLINE, FX_LIFT, FX_SPOTLIGHT, FX_SHIMMER, FX_PULSE, FX_WASH, FX_COUNT };
    constexpr unsigned fxBit(HlFx f) {
        return 1u << f;
    }
    struct SHlStyle {
        unsigned mask    = 0;
        float    r = 1, g = 1, b = 1;
        double   opacity = 0.5, thick = 2, gap = 0, glow = 18; // logical px
        int      home    = 1;                                   // 0 outline, 1 ghost, 2 corners, 3 dot, 4 none
        bool     operator==(const SHlStyle&) const = default;
    };
    // A style and the one it replaces: both are drawn while `xf` runs from 1 to 0, which is the blend of a live change.
    struct SFxSet {
        SHlStyle cur, prev;
        SAnim    xf;
        bool     init = false;
    };

    enum class EBoxStyle { Slats, Slips, Beads };

    // Where an item of the box row lives. Global logical px; all of it inside the gap under the bar.
    struct SBoxSlot {
        EBoxStyle style = EBoxStyle::Slats;
        bool      pip = false;       // no room for a surface: a tab on the bar's bottom edge
        bool      hidden = false;    // overflow: only shows when the "+N" chip is hovered
        bool      valid = false;
        double    left = 0, slotW = 0;             // the whole horizontal slot (hover and click zone)
        double    barBottom = 0, g = 0, h = 0;     // bar's bottom edge, the gap, strip height
        double    stripLeft = 0, w = 0, top = 0;   // the surface strip at rest
        double    cx = 0;                          // its centre x
        double    ih = 0;                          // icon size
        double    peekCx = 0, peekTop = 0, peekW = 0;
        double    monX = 0, monW = 0, monH = 0;
    };

    struct SState {
        PHLWINDOWREF window;
        void*        key = nullptr;

        SAnim        tiltYaw, tiltPitch, flip, park;
        SAnim        dragDim;   // 0 at rest .. 1 while the window is in the hand (drag_opacity applies)
        SSpring      dragYaw, dragPitch, dragRoll, dragLift, dragScale, dragLagX, dragLagY;
        Vec2         dragGrab{0.0, -0.35}; // normalized grab offset in [-0.5, 0.5]
        int          dragFxMode = 0;       // 0=off, 1=tilt, 2=glass, 3=cloth, 4=accordion, 5=echoes, 6=emulsion, 7=deck, 8=peel, 9=threads

        // Rich grab/drag effect state (dragfx.cpp) — all fixed-size inline arrays, zero heap allocs.
        struct SDragFx {
            static constexpr int CLOTH_W = 9, CLOTH_H = 7;
            static constexpr int TRAIL_N = 24;
            static constexpr int EMUL_N  = 8;
            static constexpr int THR_N   = 8;

            struct SClothNode {
                double ox = 0, oy = 0, oz = 0;
                double pox = 0, poy = 0, poz = 0;
            };
            struct STrail {
                Vec2   pos;
                double yaw = 0, roll = 0;
                double t   = 0;
            };
            struct SThreadNode {
                double x = 0, y = 0, px = 0, py = 0;
            };

            bool   active      = false;
            bool   wasDragged  = false;
            double time        = 0.0; // seconds while active
            double releaseT    = 0.0; // seconds since release (0 while grabbed)
            double grabA       = 0.0; // 0..1 smooth grab envelope
            double distDragged = 0.0; // total logical px moved since grab
            Vec2   grabStartPos;      // window top-left at grab start
            Vec2   lastBoxPos;        // previous tick window top-left
            Vec2   lastVel;           // impulse preserved at the instant of release
            bool   haveBoxPos  = false;

            // Cloth (9x7 Verlet)
            std::array<SClothNode, CLOTH_W * CLOTH_H> cloth{};
            bool                                      clothInit = false;

            // Accordion (4 articulated panels)
            std::array<SSpring, 4> accAng{};
            std::array<double, 3>  accFlash{};
            bool                   accVert = false; // vertical drag -> horizontal blinds

            // Echoes & Deck trail ring buffer
            std::array<STrail, TRAIL_N> trail{};
            int                         trailHead  = 0;
            int                         trailCount = 0;
            double                      trailAccum = 0.0;

            // Emulsion (liquid dent + wake + release ripple)
            std::array<Vec2, EMUL_N> emulPts{};
            int                      emulCount = 0;
            double                   emulDent  = 0.0; // 0..1 depth at cursor
            double                   emulRip   = 0.0; // 0..1 release wave progress

            // Peel (magnetic steel plate)
            SSpring peel;            // 0 stuck .. 1 fully peeled off
            bool    peelPopped = false;

            // Threads (2x8 Verlet silk filaments)
            std::array<SThreadNode, THR_N> thrL{}, thrR{};
            bool                           thrInit  = false;
            double                         thrTensL = 0.0, thrTensR = 0.0;
        } dfx;

        bool         parked  = false;
        bool         flipped = false;
        bool         floatedByPark = false;
        bool         inputBlocked  = false; // no_focus applied
        int          side    = -1; // -1 left, +1 right
        uint64_t     seq     = 0;
        Vec2         slot;         // parked centre, global layout coordinates
        double       parkYaw = 0;  // signed
        double       parkScaleV = 1, parkZ = 0;

        // drag sampling
        Vec2         lastPos;
        bool         haveLast = false;
        double       velX = 0, velY = 0;
        bool         dragging = false;

        // back face
        SP<Render::ITexture> card;
        Vec2                 cardSize;
        std::string          cardClass, cardTitle;

        bool                 dead = false;

        // Where the window was last drawn (pose and box), so a tick only damages what really moved.
        Pose                 lastPose;
        Camera               lastCam;
        CBox                 lastBox;
        bool                 poseKnown = false;

        // minimized into the box: an item of the row that lives in the gap under the bar
        bool         boxed         = false;
        bool         floatedByBox  = false; // it was tiled; re-tiled when it comes back
        SAnim        boxA;                  // 0 in place .. 1 resting in the row
        SAnim        boxHover;              // 0 at rest .. 1 peeking
        SAnim        boxRow;                // 0 .. 1: its row is shown (cross-fades when the workspace changes)
        SSpring      boxSx;                 // the item's left edge, so the row glides when it changes
        bool         boxPlaced = false;
        Vec2         boxOrigin;             // where it started from, global centre
        SBoxSlot     boxSlot;               // its place in the row (layout targets), global
        uint64_t     boxSeq = 0;

        // overview
        bool         ovItem = false;
        bool         ovPicked = false; // picked: may take pointer focus again while the view closes
        int          ovGroup = 0; // workspace id; -1 for the desktop strip
        bool         ovInit = false;
        Vec2         ovBoxSz;
        SOvPose      ovTgt, ovCur;
        SAnim        hoverA;
        // A window of a workspace that is not showing is drawn from a downscaled snapshot, refreshed now and then,
        // instead of being rendered in full every frame (see overview.cpp, transformer.cpp).
        SP<Render::IFramebuffer> snap;
        bool                     snapOK = false;
        bool                     snapDirty = true;  // the client committed since the snapshot was taken
        uint8_t                  snapMisses = 0;    // consecutive forced frames where Hyprland skipped rendering this window
        CHyprSignalListener      snapListener;
        Vec2                     snapBox;       // the window box (logical) the snapshot was taken at
        uint64_t                 snapFrame = 0;  // the frame it was last captured in (the matte pass of a blurred window comes second)
        bool                     noBlurSet   = false; // our noBlur override is on the window
        bool                     noShadowSet = false; // our noShadow override is on the window

        // desktop widget
        bool         widget       = false;
        bool         widgetKeep   = false;  // kept original size & place (dragged to top edge)
        bool         glance       = false;  // at its remembered small size
        Vec2         fullSize;
        bool         coverBlocked = false; // no_focus because a normal window is above the pointer
        bool         wasFloating  = true, wasPinned = false;
        CBox         widgetPrev;
        PHLWORKSPACEREF prevWs;
        bool         noBarInjected = false;
        bool         wHover = false;
        int          wBtnHover = 0;        // 0 none, 1 grip, 2 lift, 3 pin
        bool         wBtnValid = false;
        CBox         wBtnBox;
        int          wBtnSide = 0;         // 0=top, 1=bottom, 2=right, 3=left, 4=inside-top
        Clock::time_point wHoverUntil{};
        SAnim        wBtnA;                // external floating toolbar alpha (0..1)
        bool         raised = false;       // drawn above every window until focus moves on
        bool         raisedLeaving = false; // widget dissolving smoothly back to the desktop background
        bool         raisedBlock = false;  // no_focus because a raised window is above the pointer
        SAnim        raisedA;              // 0 resting in background .. 1 momentarily lifted above windows
        SAnim        riseA;               // 0 resting in the desktop .. 1 risen (hovered or focused)
        SAnim        morph;               // push into / rise out of the desktop, 0..1
        bool         morphing = false;
        Vec2         morphFrom;           // where the window started, global centre
        double       morphScale = 1, morphDip = 0;
        Vec2         wGoal, restTL;       // settle target and last resting top-left, global
        SSpring      wx, wy;
        bool         wMoving = false;

        // window switcher: drawn by the switcher above every window (the normal draw is swallowed)
        bool         swDraw     = false;
        int          swKind     = 0;       // 1 lifted in place, 2 summoned (hidden window fetched to centre stage)
        bool         swLeaving  = false;   // going away: released when its animation ends
        int          swOrigin   = 0;       // 0 surface, 2 minimized, 3 other workspace (1 is unused)
        int          swWs       = 0;
        Pose         swFrom, swTo, swCur;
        double       swFogFrom = 0, swFogTo = 0, swFog = 0;
        double       swShadeFrom = 0, swShadeTo = 0, swShade = 0;
        SAnim        swA;
        // carousel styles (carousel.cpp)
        bool         swHold = false;       // a fullscreen window while the carousel is up: its transformer blocks direct scanout
        bool         swWing = false;       // shown in a side-workspace preview wing while the switcher is up
        bool         swCar = false;        // posed by the carousel (swCur is recomputed every tick)
        Pose         swOrig;               // where it comes from when the session opens
        double       swOrigFog = 0;
        SAnim        swIn;                 // 0 at its origin .. 1 in the carousel
        double       penA = 0, penW = 0;   // Cradle: the swing angle (degrees) and its speed
        bool         swRe = false;         // re-posed by a live change of style: swIn runs from where it was
        double       swReShade = 0;
        double       swSlide = 0;          // carousel: an offset (in slots) a window still has to slide off after the order changed
        Clock::time_point swSlideT;

        // Show desktop (reveal): parted to the nearest screen edge so desktop widgets can be used freely
        bool         deskItem      = false;
        bool         deskUnblocked = false; // no_focus released while closing so workspace switches/clicks keep focus
        int          deskEdge      = 0;     // 0=left, 1=right, 2=top, 3=bottom
        Pose         deskPose;
        SAnim        deskHover;            // 0 rest .. 1 gently nudged inward on hover

        // The user asked for this window to be displaced; input does not reach it normally.
        bool userActive() const;
        // Pointer focus must skip this window.
        bool inputWanted() const {
            return userActive() || (ovItem && !ovPicked) || (deskItem && !deskUnblocked) || coverBlocked || raisedBlock;
        }
        // Nothing left to animate and nothing displaced.
        bool settled() const;
    };

    struct SDesktop {
        SAnim              p;             // 0 normal .. 1 windows parted to screen edges
        bool               active  = false;
        bool               open    = false;
        bool               gesture = false;
        bool               isPinch = false;
        bool               blurOff = false; // noBlur override on parted windows while Show Desktop is active
        int                style   = 0;     // 0 = thumbs (Mode A), 1 = edges (Mode B)
        double             gesStart = 0;
        double             gesAcc   = 0;
        double             gesVel   = 0;
        Clock::time_point  gesT{};
        PHLMONITORREF      mon;
        PHLWORKSPACEREF    ws;
        PHLWINDOWREF       focusOnEnd;
        void*              hovered = nullptr;
        std::vector<void*> items;
    };

    struct SOverview {
        SAnim                 p;            // 0 flat desktop .. 1 overview
        bool                  active  = false; // items exist and workspaces are forced
        bool                  open    = false; // target state once released
        bool                  gesture = false;
        bool                  gestureClosing = false;
        double                gestureP = 0, gestureVel = 0;
        bool                  gestureLive = false; // updates arrive: the frame shows the finger's progress a moment ahead
        Clock::time_point     gestureT;
        PHLMONITORREF         mon;
        std::vector<void*>    items;
        struct SForcedWs {
            PHLWORKSPACEREF ws;
            float           alpha  = 1.F;
            Vector2D        offset = {};
            bool            saved  = false;
        };
        std::vector<SForcedWs>       forced; // flagged for rendering during the frame being drawn
        std::vector<PHLWORKSPACEREF> others; // workspaces other than the showing one that have items
        PHLWORKSPACEREF       refreshWs;     // the workspace whose snapshots are retaken this frame
        size_t                refreshNext = 0;
        SP<CEventLoopTimer>   timer;
        bool                  blurOff = false;
        bool                  takePending = false;
        void*                 sel = nullptr;
        void*                 pressed = nullptr;
        void*                 drag = nullptr;
        Vec2                  pointer, pressPos, dragOff;
        CBox                  mainRegion; // global coordinates
        CBox                  strip;      // bottom Desktop Bar for desktop-anchored widgets
        bool                  hasStrip = false;
        bool                  dropStrip = false; // dragged normal window hovering the Desktop Bar
        struct SCard {
            int  ws;
            CBox region;
            bool empty = false;
            bool left  = false;
        };
        std::vector<SCard>    cards;
        struct SCardAnim {
            Vec2   centre;
            Vec2   size;
            double yaw   = 0;
            double z     = 0;
            double scale = 1;
            double alpha = 0;
            bool   init  = false;
        };
        std::map<int, SCardAnim> cardCur;
        std::map<int, SCardAnim> cardTgt;
        int                   dropWs = 0;       // card the dragged window is over
        bool                  dropValid = false;
        int                   hoverCardWs = 0;  // side workspace card hovered while not dragging
        struct SLabel {
            int  ws;
            Vec2 anchor;
            bool side  = false;
            bool empty = false;
        };
        std::vector<SLabel>   labels;
        int                   curWs = 0;
        double                scrollAcc = 0;
        Clock::time_point     scrollT;
        int                   panelHover   = -1;
        bool                  panelPressed = false;
        void*                 hoverKey     = nullptr; // window currently hovered by pointer (shows Desktop|Pin badge)
        void*                 toolHoverKey = nullptr;
        int                   toolHoverKind = 0;      // 1 desktop/lift, 2 pin, 3 close
        bool                  toolPressed  = false;
        std::vector<uint32_t> swallowedKeys;
    };

    // The window switcher (ALT+TAB), design "Sounding": it never moves a window you can already see, it only
    // fetches the ones you cannot.
    struct SSwitcher {
        bool                       active = false;   // Alt is held: the selection is open
        bool                       shown  = false;   // past the gate: the UI is up
        bool                       visual = false;   // something is still drawn (fade-outs after the commit)
        bool                       dirty  = false;
        bool                       ladderOnly = false;   // the candidate cannot be drawn (hidden behind a fullscreen window)
        bool                       pendingEnter = false; // stepping fast: the preview plays once the selection rests
        PHLMONITORREF              mon;
        PHLWORKSPACEREF            ws;                // the workspace shown when it opened
        std::vector<PHLWINDOWREF>  order;             // recency, frozen at open; [0] is the current window
        int                        idx = 0;
        Clock::time_point          openedAt, lastStep, tabDownAt, nextRepeat;
        SAnim                      dim;
        void*                      cand = nullptr;   // the window being previewed
        std::vector<void*>         drawn;            // states drawn by the switcher, under to over
        uint32_t                   tabHeld = 0;
        int                        repeatDir = 1;
        std::vector<uint32_t>      swallowed;

        // The carousel styles (noria, reel, cradle; carousel.cpp). style 0 is Sounding, which uses none of this.
        int                        style = 0;
        long                       tgt = 0;           // the unwrapped slot the wheel is heading for; idx = tgt mod n
        double                     phi = 0, vel = 0, acc = 0; // the wheel: slot, slots/s, slots/s^2 (a damped spring)
        Clock::time_point          carT;
        bool                       carInit = false;
        bool                       leaving = false;   // commit or Esc: everything goes home
        bool                       escaped = false;
        SAnim                      leaveA;            // 0..1
        SAnim                      capA;              // the caption under the selection
        int                        capIdx = -1;
        SAnim                      homeA;             // cross-fade of the home outline
        CBox                       homeNow, homePrev; // logical global px; w < 0: none
        int                        homeKindNow = 0, homeKindPrev = 0, homeWsNow = 0, homeWsPrev = 0; // 0 rect, 1 chevron left, 2 chevron right
        int                        homeIdx = -1;
        double                     homeRound[2] = {0, 0};
        Clock::time_point          lastRapid;
        int                        dirLast = 1;
        bool                       spinning = false;
        void*                      selKey = nullptr;  // the selection after a commit: it glides home on its own
        double                     sinkY = 0;         // Noria: how far the hub has dropped (fraction of the height)
        struct SItem {
            PHLWINDOWREF w;
            void*        key = nullptr;
            int          idx = 0;
            double       d = 0;
            Pose         pose;
            double       fog = 0, shade = 0, label = 0;
            int          origin = 0, ws = 0;
            bool         placard = false;
            Vec2         apex;   // Cradle: where its threads meet on the rail
            bool         hang = false;
            bool         dying = false; // a window that was closed from the switcher, on its way out
        };
        // A window closed from the switcher (the (x) or Alt+X) leaves the carousel at once: it is out of `order`, a ghost of
        // it shrinks and fades where it was, and the close request goes to the app a little later (so the app cannot make
        // the card vanish mid-way). If the app refuses to close, the window is put back.
        struct SDying {
            void*             key = nullptr;
            PHLWINDOWREF      w;
            Pose              pose;
            double            fog = 0, shade = 0, d = 0;
            int               origin = 0, ws = 0;
            Clock::time_point t0;
            bool              closed = false;      // the close request was sent
            int               oldIdx = 0;
        };
        std::vector<SDying>        dying;
        void*                      closeHover = nullptr; // the window whose (x) the pointer is on
        void*                      hoverKey   = nullptr; // window card currently hovered by pointer (shows Desktop|Pin badge)
        void*                      toolHoverKey = nullptr;
        int                        toolHoverKind = 0;    // 1 desktop/lift, 2 pin
        Vec2                       pointer;              // last seen pointer position (global logical px)
        bool                       pointerKnown = false;
        double                     scrollAcc = 0;        // accumulated scroll wheel / touchpad axis units
        Clock::time_point          scrollT;
        bool                       blurOff = false;      // our noBlur override is on for switcher windows
        bool                       slideLive = false;    // some window is still sliding to its new slot
        std::vector<SItem>         items;            // this frame's carousel, computed by the tick
        SP<Render::ITexture>       scrimTex;
        double                     scrimW = 0, scrimH = 0;
        // sticky mode (swsticky.cpp): opened by the three-finger swipe down or switcher_open(), it stays open without Alt
        bool                       sticky   = false;
        bool                       gesOpen  = false;  // the opening swipe is still following the fingers
        double                     gesP     = 0;      // its progress, 0 to 1
        bool                       gesTrack = false;  // a stepping swipe follows the fingers: the wheel is at tgt + gesX
        double                     gesX = 0, gesV = 0; // slots (positive: towards the next window) and slots per second
        // the settings panel (settings.cpp)
        SAnim                      kA;               // backdrop darkness: the scale of the scrim's alpha
        SAnim                      thumbA;           // the size of the neighbouring windows (thumbnails setting)
        SAnim                      liftA;            // 0..1: the lift effect (the selection rises, the others dim)
        CBox                       fxBox;            // where the selection was last drawn, logical global px (damage for animated effects)
        SAnim                      styleXf;          // 1 .. 0: the old style's furniture (rail, ladder, strip) fades out
        int                        prevStyle = 0;
        SAnim                      scrimFade;        // 1 .. 0: the carousel's scrim fading out when the style turns to Sounding
        SAnim                      scrimIn;          // 1 .. 0: the carousel's scrim not there yet, when the style turns from Sounding
        int                        panelHover = -1;  // row * 16 + segment under the pointer, 1000+p tab, 2000 gear/min, -2 body, -1 off
        // side-workspace wing visualizer when switcher_workspaces is enabled
        struct SWingItem {
            PHLWINDOWREF w;
            void*        key = nullptr;
            int          ws  = 0;
            Pose         pose;   // global logical centre, scale, yaw, z, alpha
            Vec2         boxSz;  // logical window size
        };
        struct SWingLabel {
            int  ws = 0;
            Vec2 anchor;         // global logical px
        };
        std::vector<SWingItem>     wings;
        std::vector<SWingLabel>    wingLabels;
        void*                      wingHover = nullptr;
    };

    struct SSwRow {
        SP<Render::ITexture> tex, texSel;
        std::string          title, cls;
        int                  origin = 0, ws = 0;
        double               scale = 0;
        // carousel: the tag, the caption under the selection, the thumbnail labels, the placard
        SP<Render::ITexture> texTag, texCap, texLabL, texLabR, texPlacard;
        double               capW = 0, placardAspect = 0;
    };

    // 3D plane of a tilted window, in monitor-local logical coordinates, so highlight effects conform to its perspective quad.
    struct SHlPlane {
        Pose   pose;
        Camera cam;
        double bw = 0, bh = 0;
    };

    class CManager {
      public:
        // Focus recency (the switcher's order) and glance
        void          onActive(PHLWINDOW w);
        uint64_t      recencyOf(void* key) const;
        void          forgetRecency(void* key);
        void          toggleGlance(PHLWINDOW w);
        // The profile log's "a frame is owed": something the plugin animates or still has to capture is in flight.
        bool          profBusy() const {
            return ov.gesture || ov.p.running || ov.takePending || sw.dim.running || sw.scrimFade.running;
        }
        bool          overlayNeeded() const {
            return ov.active || desk.active || boxNeeded() || snapNeeded();
        }

        // Smooth optical cross-dissolve when a floating window actually rises in Z-order over overlapping floating windows.
        struct SFloatFade {
            std::vector<PHLWINDOWREF> prevs; // windows previously stacked above `cur`, bottom-to-top
            PHLWINDOWREF              cur;
            SAnim                     a;
            bool                      active = false;
        } m_floatFade;
        std::vector<void*>     m_floatOrder;
        std::vector<void*>     m_floatCurOrder;
        std::vector<PHLWINDOW> m_floatCurWins;
        void*                  m_floatWs  = nullptr;
        void*                  m_floatMon = nullptr;
        void               floatFadeSyncZOrder();
        void               floatFadeTick(const Clock::time_point& now, bool& moving);
        void               drawFloatFade(Render::CRenderContext& ctx);
        void               cancelFloatFade();

        // Magnetic window snapping + push-past-screen-edge stretch preview (snap.cpp).
        struct SSnap {
            enum class EZone : int { None = 0, Left, Right, Top, Bottom, TopLeft, BottomLeft, TopRight, BottomRight };
            bool          dragging   = false;
            bool          snapOn     = false;
            void*         key        = nullptr;
            PHLWINDOWREF  win;
            PHLMONITORREF mon;
            Vec2          origWinTL;
            Vec2          origCursor;
            Vec2          dragStartCursor;
            double        winW = 0, winH = 0;
            bool          hasGuideX = false, hasGuideY = false;
            double        guideX = 0, guideX0 = 0, guideX1 = 0;
            double        guideY = 0, guideY0 = 0, guideY1 = 0;
            SAnim         guideA;
            EZone         zone     = EZone::None;
            CBox          target;
            CBox          curBox;
            bool          curValid = false;
            SAnim         previewA;
            std::string   label;
        } snap;
        struct SSnapSaved {
            double origW = 0, origH = 0;
            double snapW = 0, snapH = 0;
        };
        std::map<void*, SSnapSaved> m_snapSaved;
        std::vector<uint32_t> m_snapSwallowed;
        bool          snapNeeded() const;
        bool          snapOnKey(uint32_t code, bool press);
        void          snapTrack(const PHLWINDOW& hand, bool draggingTiled);
        void          snapTick(const Clock::time_point& now, double dt, bool& moving);
        void          snapDrawOverlay(Render::CRenderContext& ctx);
        void          snapCancel();
        void          forgetSnapSaved(void* key);
        // minimize into the box
        struct SBoxHint {
            bool          on = false;
            bool          widgetMode = false;
            SAnim         a;
            CBox          slot;       // where the dragged window would hang (the ghost), global
            double        edgeY = 0;  // the box's front edge (bottom of the bar), global
            double        x0 = 0, x1 = 0; // the row's extent, for the lip
            PHLMONITORREF mon;
        } boxHint;
        // What a minimized window looks like right now: its pose, its camera and how far it is peeking.
        struct SBoxEval {
            Pose   pose;
            Camera cam;
            double mix  = 0; // 0 resting .. 1 peeking
            double fog  = 0; // 0 .. 1 of the rest fog
            double pf   = 0; // 0 in its window place .. 1 in the row
        };
        struct SBoxChip {            // the "+N" chip at the end of a full row
            PHLMONITORREF mon;
            void*         ws = nullptr;
            double        left = 0, w = 0, top = 0, h = 0;
            int           n = 0;
        };
        std::vector<SBoxChip> m_boxChips;
        struct SBoxVirtual {         // the window in the hand over the bar: the row makes room for it
            bool            on = false;
            PHLMONITORREF   mon;
            PHLWORKSPACEREF ws;
            double          W = 1, H = 1;
        } m_boxVirtual;
        bool          boxNeeded() const;
        void          minimize(PHLWINDOW w, std::optional<CBox> saved = std::nullopt);
        void          unminimize(PHLWINDOW w, bool instant = false);
        void          toggleMinimize(PHLWINDOW w);
        void          layoutAllBoxes();
        void          boxTick(const Clock::time_point& now, double dt, bool& moving);
        void          boxTrack(const PHLWINDOW& hand, bool draggingTiled);
        void          boxOnMove(Vec2 pos);
        PHLWINDOW     boxHitAt(Vec2 pos, bool* viaPeek = nullptr);   // the minimized window whose slat, peek or fan card holds the point
        void          drawBoxFx(Render::CRenderContext& ctx, bool backdrop);
        void          drawBoxLate(Render::CRenderContext& ctx);
        double        boxEdgeY(const PHLMONITOR& mon) const;   // bottom of the reserved top area (the bar)
        double        boxZoneBottom(const PHLMONITOR& mon) const; // a drop above this minimizes
        bool          boxEligible(const PHLWINDOW& w) const;
        bool          boxActive(const SState& s) const;
        SBoxEval      boxEval(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const;
        Pose          boxStartPose(const SState& s, const PHLWINDOW& w) const; // where the switcher lifts it from
        double        boxMargin(const SState& s, double* bottom) const;
        void*         m_handKey = nullptr;
        bool          m_handFloating = false;
        CBox          m_handStart;
        bool          m_boxBusy = false;
        double        m_boxSig = 0;
        void*         m_boxPeek = nullptr;        // the item that is peeking (or the fan owner)
        void*         m_boxCand = nullptr;        // the item the pointer is on, waiting for its intent time
        Clock::time_point m_boxCandSince, m_boxLeaveSince;
        bool          m_boxLeaving = false;
        bool          m_boxFan = false;           // the "+N" chip is hovered: hidden items peek
        PHLMONITORREF m_boxFanMon;
        SP<Render::ITexture> boxIcon(const std::string& cls, double px);
        SP<Render::ITexture> boxChip(const std::string& text, double px, double wpx, double hpx);
        SP<Render::ITexture> boxSlip(const std::string& cls, const std::string& title, double wpx, double hpx);
        SP<Render::ITexture> boxCaption(const std::string& cls, const std::string& title, double wpx, double hpx);
        SP<Render::ITexture> boxSolid(const CHyprColor& c);
        std::map<std::string, SP<Render::ITexture>> m_boxTex;

        // window switcher
        SSwitcher     sw;
        bool          swOnKey(uint32_t code, bool press);
        void          swSwitch(int dir);
        bool          swOpen(int dir, bool sticky = false);
        void          swStep(int dir);
        void          swCommit();
        void          swCancel();
        void          swTick(const Clock::time_point& now, bool& moving);
        void          drawSwitcher(Render::CRenderContext& ctx);
        bool          swEnabled() const;
        void          swPreRender();
        uint64_t      m_frameNo = 0;
        void          ovFrameBegin();   // before a frame: which workspaces render, whether blur is off
        void          ovFrameEnd();
        void          ovReleaseForced();
        void          ovSetBlurOff(bool off);
        void          syncBlur();
        void          ovArmTimer();
        void          ovRefreshTick();
        void          drawSnaps(Render::CRenderContext& ctx);
        void          captureSnap(Render::CRenderContext& ctx, SState& s, const SP<Render::ITexture>& tex, const CBox& box, const CBox& inBox, double scale,
                                  DRMFormat format, NColorManagement::PImageDescription desc);
        bool          wantsSnap(const SState& s, const PHLWINDOW& w, const PHLMONITOR& mon) const;
        void          releaseBlur();
        // settings panel (settings.cpp, ui.cpp)
        bool          swPanelOn() const;
        // The backdrop is modal while the switcher shows: the pointer reaches nothing under it.
        bool          swModal() const {
            return sw.active && sw.shown;
        }
        bool          m_modalWas = false;
        void          swModalTick();
        void          swModalSuppress();                       // pointer focus cleared; called on every motion while modal
        bool          swMouseButton(bool press, uint32_t button); // BTN_SIDE and BTN_EXTRA open and step the switcher (option mouse_buttons)
        void          swPanelDraw(Render::CRenderContext& ctx);
        int           swPanelAt(Vec2 pos) const;          // row * 16 + segment, 1000+p tab, 2000 gear/minimize, -2 body, -1 outside
        int           panelAt(const PHLMONITOR& mon, Vec2 pos) const;
        CBox          swPanelBox(const PHLMONITOR& mon) const; // logical global px
        CBox          panelBtnBox(const PHLMONITOR& mon) const;
        CBox          panelAreaBox(const PHLMONITOR& mon) const;
        void          panelDrawOn(Render::CRenderContext& ctx, const PHLMONITOR& mon, double ui, int hover, bool sticky, bool immediate);
        bool          panelClick(int at);
        void          panelSetOpen(bool open);
        bool          m_panelOpen = false;
        void          swOnMove(Vec2 pos);
        bool          swOnButton(bool press, uint32_t button, Vec2 pos);
        bool          swOnAxis(double delta, int32_t deltaDiscrete, bool horizontal, Vec2 pos);
        void          swSet(int row, int seg);
        void          swCycle(int row, int dir);
        bool          swPanelKey(uint32_t code, bool shift);
        int           swSettingIndex(int row) const;
        const SPRow&  swRow(int row) const;
        void          swPageSet(int p);
        void          swSetOpt(const char* key, const std::string& v);
        double        thumbTarget() const;
        int           m_panelPage = 0;
        void          swApplySettings();
        void          debugPanel();
        void          swRestyle(int style);
        void          resetSettings();
        const SPanelGeo& uiPanelGeo(double scale, int page);
        SP<Render::ITexture> uiPanel(double scale, int page, const std::array<int, 7>& sel, int hover, bool sticky = false);
        SP<Render::ITexture> uiPanelBtn(double scale, bool hover);
        SP<Render::ITexture> uiWidgetLiftBtn(double scale, int hover, bool pinned);
        SP<Render::ITexture> uiTopHintPill(double scale);
        std::map<int, SPanelGeo> m_panelGeo;
        std::map<std::string, SP<Render::ITexture>> m_panelTex;
        uint32_t      m_panelButton = 0xFFFFFFFF; // the button whose release is swallowed
        bool          swSessionOn() const { return sw.visual && sw.style != 0; }
        SP<Render::ITexture> uiSwRow(const std::string& cls, const std::string& title, int origin, int ws, bool selected, double scale);
        SP<Render::ITexture> uiCaption(const std::string& text, double scale);
        SP<Render::ITexture> uiCarCaption(const std::string& cls, const std::string& title, int origin, int ws, const std::string& note, double maxW, double scale, bool badge = true);
        SP<Render::ITexture> uiThumbLabel(const std::string& cls, const std::string& hint, bool hintLeft, double scale);
        SP<Render::ITexture> uiPlacard(const std::string& cls, const std::string& title, double aspect, double scale);
        SP<Render::ITexture> uiChevron(bool left, int ws, double scale, const SHlStyle& hl);
        SP<Render::ITexture> uiScrim(double w, double h);
        std::map<void*, SSwRow> m_swRows;
        // highlight effects (highlight.cpp)
        SFxSet        m_fxSw, m_fxOv;
        bool          m_hlImmediate = false; // draw at once (inside a pass element) instead of queueing
        SAnim         m_liftOv;            // the overview's lift effect
        std::map<std::string, SP<Render::ITexture>> m_hlTex;
        SHlStyle      hlBuild(const char* effectOpt) const;
        void          hlRefresh(bool animate);
        void          hlSet(SFxSet& set, const SHlStyle& next, bool animate);
        bool          hlAnimated(const SFxSet& set) const;   // shimmer or pulse is showing: frames are owed
        // under: the effects that go behind the window (glow, spotlight); otherwise the ones in front of it. Boxes are monitor-local pixels.
        // When `plane` is non-null and tilted, effects are projected in the window's 3D plane instead of an axis-aligned box.
        void          hlDraw(Render::CRenderContext& ctx, const SFxSet& set, const CBox& box, double round, double a, double S, bool under, const SHlPlane* plane = nullptr);
        void          hlDrawOne(Render::CRenderContext& ctx, const SHlStyle& st, const CBox& box, double round, double a, double S, bool under, const SHlPlane* plane = nullptr);
        void          hlHome(Render::CRenderContext& ctx, const SHlStyle& st, const CBox& box, double round, double a, double S);
        void          hlPreviewDraw(Render::CRenderContext& ctx, const CBox& panel, double ui);
        SP<Render::ITexture> hlRing(int C, double R, double T, const SHlStyle& st, int quad, const char* tag);
        SP<Render::ITexture> hlGlowTex(double pad, double rr, const SHlStyle& st, int piece, double strength);
        SP<Render::ITexture> hlDot(double d, const SHlStyle& st);
        // carousel (carousel.cpp)
        void          carShow(double dim0 = 0.0, bool follow = false);
        void          carStep(int dir, bool rapid);
        void          carCancel();
        void          carCommit(const PHLWINDOW& w);
        void          carTick(const Clock::time_point& now, bool& moving);
        void          carDraw(Render::CRenderContext& ctx);
        void          swDrawSounding(Render::CRenderContext& ctx);
        void          swScrim(Render::CRenderContext& ctx, double ui, const CBox& full); // the carousel's backdrop at this strength
        void          carBuild();                 // lays the carousel out for this frame, poses the windows, grows and prunes the drawn set
        void          carHome();                  // the home outline of the selection, once the wheel rests
        Pose          carAway(const PHLWINDOW& w, SState& s, const Pose& car, int origin) const; // where a window goes when the carousel ends
        Pose          carOrigin(const PHLWINDOW& w, SState& s, const Pose& car, int origin, int slot, double* fog) const; // where it comes from
        int           carStyleFromConfig() const;
        SSwRow&       swRowOf(const PHLWINDOW& w, int origin, int ws, double S);
        bool          m_swDrawing = false; // queueing the switcher's window draws
        bool          m_swPhase   = false; // the pass is executing them
        bool          m_swWingCap = false; // capturing a side-workspace wing snapshot via switcher transformer
        bool          m_tabDown   = false;
        void          swBuildWings();
        void          swClearWings();
        void          swDrawWings(Render::CRenderContext& ctx, double ui);
        void*         swWingAt(Vec2 pos) const;
        void          swDamageWing(void* key);
        void          debugSwitcher();
        // sticky mode (swsticky.cpp)
        bool          swStickyOpen(bool follow, int dir = 1);                // opens a sticky session; with `follow` the opening is driven by swStickyOpenUpdate
        void          swStickyOpenUpdate(double progress, double vel);
        void          swStickyOpenEnd(bool commit, double vel);
        void          swToggleSticky();
        void          swSettings(int page, bool toggle);        // the settings panel on its own: a sticky session is its live preview
        void          swTrackStart();                           // a stepping swipe begins: the wheel leaves the spring
        void          swTrackUpdate(double slots, double vel);
        void          swTrackEnd(bool cancelled);
        bool          swStickyKey(uint32_t code, bool shift);   // arrows, Enter, Space: true when taken
        int           swWindowAt(Vec2 pos) const;               // the index in sw.order of the window drawn at the point, -1 for none
        int           swLadderAt(Vec2 pos) const;               // the index in sw.order of the ladder row at the point, -1 for none
        bool          swVertical() const {
            return sw.style == 2; // Reel: its windows are stepped up and down
        }
        std::vector<std::pair<std::string, std::string>> swHintItems() const;
        // closing a window from the switcher (switcher.cpp, carousel.cpp)
        struct SCloseBtn {
            void*        key = nullptr;
            PHLWINDOWREF w;
            Vec2         c;         // centre, global logical px
            double       r = 11;    // radius
            double       a = 1;     // opacity
        };
        struct SToolBadge {
            void*        key      = nullptr;
            PHLWINDOWREF w;
            CBox         box;            // capsule badge rect, global logical px
            CBox         bridge;         // hover bridge between window card and badge
            double       deskW    = 86.0;
            double       a        = 1.0;
            bool         isWidget = false;
            bool         pinned   = false;
        };
        std::vector<SCloseBtn>    swCloseButtons(const PHLMONITOR& mon) const;
        std::optional<SToolBadge> swToolBadge(const PHLMONITOR& mon) const;
        PHLWINDOW                 swCloseAt(Vec2 pos) const;
        PHLWINDOW                 swCardAt(Vec2 pos) const;
        PHLWINDOW                 swToolAt(Vec2 pos, int* kindOut = nullptr, bool* onBridgeOut = nullptr) const;
        void                      swDamageToolBadge(void* key);
        void          swCloseWindow(const PHLWINDOW& w);
        void          swCloseSelected();
        void          swFlushClose();
        void          swReorder(const std::function<void()>& mutate);
        void          swRefreshOrder();
        void          swDropAt(int i);
        void          swDyingTick(const Clock::time_point& now);
        double        swSlideOf(const SState& s) const;
        SP<Render::ITexture> uiClose(bool hover, double scale);
        SP<Render::ITexture> uiWinToolBadge(double scale, int hover, bool isWidget, bool pinned);
        SP<Render::ITexture> uiBadge(int origin, int ws, double scale, bool big);

        // Window quick actions shared by Overview & Switcher
        void                      toggleWindowDesktop(PHLWINDOW w);
        void                      toggleWindowPin(PHLWINDOW w);
        std::optional<SToolBadge> ovToolBadge(const PHLMONITOR& mon) const;
        std::optional<SCloseBtn>  ovCloseBtn(const PHLMONITOR& mon) const;
        PHLWINDOW                 ovToolAt(Vec2 pos, int* kindOut = nullptr, bool* onBridgeOut = nullptr) const;

        bool          animationsEnabled() const {
            return animationsOn();
        }
        // Three-finger swipes (gesture.cpp). The role says who handles it: the overview alone, a switcher session when one is
        // up (otherwise the caller's fallback), or that and the opening of the sticky switcher. False: not taken.
        enum class ESwipeRole { Overview, Switcher, Opener };
        bool          swipeStart(ESwipeRole role, const std::string& declared, const std::string& dir, double dx, double dy, int fingers);
        void          swipeUpdate(double dx, double dy);
        void          swipeEnd(bool cancelled);
        int           m_swipeKind = 0;   // 0 none, 1 overview, 2 opening the switcher, 3 stepping it, 4 commit or cancel it
        std::string   m_swipeDeclared;   // up, down, left or right: how the gesture was declared
        int           m_swipeSign = 0;   // the sign of the delta along the declared axis while the fingers move along the swipe; 0 until seen
        double        m_swipeAcc = 0;    // distance travelled along the swipe
        double        m_swipeVel = 0;    // its speed, smoothed (progress or slots per second)
        int           m_swipeAction = 0; // kind 4: 1 commit, 2 cancel
        bool          m_swipeFired = false;
        Clock::time_point m_swipeT;
        void          vlog(const std::string& line) const;
        SP<Render::ITexture> uiLegend(const std::vector<std::pair<std::string, std::string>>& items, double scale);
        SP<Render::ITexture> uiSheet(double scale);
        SP<Render::ITexture> uiEmptyWsCard(double scale, int state);
        void          drawUi(Render::CRenderContext& ctx, double alpha);
        std::map<std::string, SP<Render::ITexture>> m_ui;
        bool          help = false;     // the full cheat sheet is showing
        // overview
        SOverview     ov;
        SDesktop      desk;
        void          deskOpen(int style = -1);
        void          deskClose(PHLWINDOW focusTarget = nullptr, bool instant = false);
        void          deskToggle(int style = -1);
        void          deskBegin(int style);
        void          deskEnd(PHLWINDOW focusTarget = nullptr);
        void          deskLayout();
        void          deskTick(const Clock::time_point& now, bool& moving);
        void          deskOnMove(Vec2 pos);
        bool          deskOnButton(bool press, uint32_t button, Vec2 pos);
        bool          deskOnKey(uint32_t code, bool press);
        void          deskDrawOverlay(Render::CRenderContext& ctx);
        bool          deskGestureStart(const std::string& mode, bool isPinch, const std::string& dir, double dy, double scale);
        void          deskGestureUpdate(double dy, double scale);
        void          deskGestureEnd(bool cancelled);
        void          deskSetProgress(double p, int style = -1);
        bool          deskActive() const {
            return desk.active;
        }
        bool          ovActive() const {
            return ov.active;
        }
        void          ovToggle();
        void          ovOpen();
        void          ovClose(bool instant = false);
        void          ovEnd();
        void          swToOverview();
        void          ovToSwitcher();
        void          ovSetProgress(double p); // gesture and debug driver
        void          ovGestureStart(bool closing);
        void          ovGestureUpdate(double dy);
        void          ovGestureEnd(bool cancelled);
        bool          ovOnButton(bool press, uint32_t button, Vec2 pos);
        void          ovOnMove(Vec2 pos);
        bool          ovOnAxis(double delta, int32_t deltaDiscrete, bool horizontal, Vec2 pos);
        bool          desktopOnAxis(double delta, int32_t deltaDiscrete, bool horizontal, Vec2 pos);
        bool          ovOnKey(uint32_t code, bool press);
        void          ovRefresh();
        void          ovDrop(SState& s, Vec2 pos);
        void          ovDropTarget(Vec2 pos);
        int           ovCardAt(Vec2 pos) const;
        void          ovDamageCard(int ws);
        void          debugItems();
        void          debugBox();
        void          drawOverlay(Render::CRenderContext& ctx, bool backdrop);

        // widgets
        void          makeWidget(PHLWINDOW w, std::optional<Vec2> where = std::nullopt, bool animate = true, std::optional<CBox> keepBox = std::nullopt);
        void          unWidget(PHLWINDOW w);
        void          toggleWidget(PHLWINDOW w);
        void          widgetCover(Vec2 pos);
        PHLWINDOW     widgetBtnHitAt(Vec2 pos, int* partOut = nullptr) const;
        void          toggleWidgetPin(PHLWINDOW w);
        void          widgetGripStart(PHLWINDOW w, Vec2 pos);
        void          widgetGripMove(Vec2 pos);
        void          widgetGripEnd();
        bool          widgetGripping() const {
            return m_gripWidget != nullptr;
        }
        void          preDrawWidgets(Render::CRenderContext& ctx);
        void          drawWidgetBtn(Render::CRenderContext& ctx, const CBox& box, int hover, bool pinned, double a);
        bool          preDrawing() const {
            return m_preDrawing;
        }
        void          setPreWidgetXform(bool on) {
            m_preWidgetXform = on;
        }
        bool          swallowsNormalDraw(const SState& s) const; // widget drawn earlier by preDrawWidgets
        void          syncInputBlock(SState& s);
        CBox          widgetRect(SState& s);
        CBox          widgetRectPublic(SState& s) {
            return widgetRect(s);
        }
        void          raiseWindow(PHLWINDOW w);
        void          lowerRaised(SState& s, bool instant = false);
        void          lowerAllRaised(bool instant = false);
        void          onDesktopClick(Vec2 pos);
        void          focusRevealed(const PHLWINDOW& w);
        void          uncoverWindow(const PHLWINDOW& w);
        bool          coveredByFloating(const PHLWINDOW& w);
        void          raisedTick(bool& moving);
        void          raisedCover(Vec2 pos);
        void          drawRaised(Render::CRenderContext& ctx);
        void          widgetDrop(PHLWINDOW d);
        void          widgetSwap(SState& a, SState& b);
        void          widgetResolve(SState* priority);
        void          widgetTick(double dt, bool& moving);
        void          widgetDecor(SState& s, bool hide);
        void          syncDecor(SState& s);     // decorations follow the state: hidden while the window is a widget
        void          widgetRules(PHLWINDOW w);
        void          releaseDecor();           // every window we hid gets its titlebar back (unload)
        void          scavengeDecor();          // a hide left behind by an earlier load is taken off (init)
        void          debugDecor();
        void          debugStale(PHLWINDOW w);
        void          onPointerRelease();
        void          applyDragAlpha(SState& s, const PHLWINDOW& w, bool restore);
        void          drawWidgetFx(Render::CRenderContext& ctx, int kind, const CBox& box, double round, double a);

        SState*       find(const PHLWINDOW& w);
        SState*       findByKey(void* key);
        SState&       ensure(const PHLWINDOW& w);

        void          tilt(PHLWINDOW w, double yaw, double pitch);
        void          reset(PHLWINDOW w, bool instant = false);
        void          resetAll(bool instant = true);
        void          park(PHLWINDOW w);
        void          unpark(PHLWINDOW w);
        void          togglePark(PHLWINDOW w);
        void          flip(PHLWINDOW w);

        // Restores the window to flat, as when a click lands on it.
        void          restore(PHLWINDOW w);

        void          tick();
        void          onPointerMove();
        void          forget(void* key);

        // Geometry. `box` is the window's full box in the caller's frame, `shift` converts layout
        // coordinates to that frame.
        Pose          poseFor(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const;
        Camera        cameraFor(const PHLMONITOR& mon, const Vec2& shift) const;
        Camera        cameraOf(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const;
        Quad          quadFor(const SState& s, const CBox& box, const Vec2& shift, const PHLMONITOR& mon) const;
        Quad          quadGlobal(const SState& s, const PHLWINDOW& w) const;

        std::map<void*, UP<SState>>& states() {
            return m_states;
        }

      private:
        void          swShow();
        void          swEnter();
        void          swLeave(bool instant);
        void          swGo(SState& s, const Pose& to, double fog, double shade, double ms, bool instant);
        void          swRelease(void* key, bool deferBlur = false);
        void          swFinish();
        Pose          swRest(const PHLWINDOW& w, const PHLMONITOR& mon) const;
        int           swOriginOf(const PHLWINDOW& w, const PHLMONITOR& mon, int* wsOut) const;
        void          swDamage();
        void          swDamageBox(const CBox& box);
        void          swDamageCloseBtn(void* key);
        void          layoutSpines(const PHLWINDOW& w);
        double        fitParkScale(const CBox& box, const PHLMONITOR& mon, int side, double yaw, double z) const;
        void          kick(SState& s);
        void          attach(SState& s);
        bool          animationsOn() const;
        double        durationMs() const;
        void          damage(const PHLWINDOW& w);
        void          damageIfMoved(SState& s, const PHLWINDOW& w);

        void          ovBegin();
        void          ovLayout();
        void          ovPick(SState* s);
        void          ovSelect(void* key);
        SState*       ovHit(Vec2 pos);
        void          ovMoveSel(int dx, int dy);
        void          ovTickItems(double dt, bool& moving, bool& fxOnly);
        void          ovDamageItem(void* key);
        bool          m_blurDirty  = true;
        bool          m_preDrawing = false;
        bool          m_preWidgetXform = false;
        std::map<void*, uint64_t> m_preWidgetsFrame;
        bool          m_dimming    = false; // some window is (or just was) in the hand and dimmed
        void*         m_dragWidget = nullptr;
        void*         m_gripWidget = nullptr;
        Vec2          m_gripOff;
        std::vector<void*> m_raisedBlocked;
        std::map<void*, uint64_t> m_recency;
        uint64_t           m_focusSeq = 0;
        void          widgetGoto(SState& s, Vec2 topLeft, bool animate);

        std::map<std::string, SP<Render::ITexture>> m_texts;
        SP<Render::ITexture> text(const std::string& s, int px, bool bold);

      public:
        // Allocating a multi-megabyte buffer is a DRM ioctl that costs 1 to 14 ms on the M2, and the view asks for dozens of
        // them while it opens (warm.cpp). Snapshot buffers are parked for `keep_warm` seconds after the view closes and
        // handed out again by size. The transformer's output buffers are kept per size: Hyprland's work-buffer pool resizes
        // whichever idle buffer it hands out, and the canvas size changes with every window and every frame, so one frame in
        // fifteen reallocated several of them.
        struct SOptCache {
            bool   badges         = true;
            bool   captions       = true;
            bool   hints          = true;
            bool   strip          = true;
            bool   close          = true;
            bool   ovTitles       = true;
            bool   ovWorkspaces   = true;
            bool   swWorkspaces   = true;
            bool   floatFocusAnim = true;
            bool   boxPeekFrame   = true;
            int    dragEffect     = 1; // 0=off, 1=tilt, 2=glass, 3=cloth, 4=accordion, 5=echoes, 6=emulsion, 7=deck, 8=peel, 9=threads
            double dragTiltMax    = 14.0;
            double snapDist       = 18.0;
            double snapPush       = 32.0;
        } m_opt;
        void          refreshOptCache();

        struct SSnapSpare {
            SP<Render::IFramebuffer> fb;
            Clock::time_point        since;
        };
        std::vector<SSnapSpare>   m_snapSpare;
        struct SSnapCacheEntry {
            SP<Render::IFramebuffer> fb;
            Vec2                     box;
            bool                     dirty = false;
            CHyprSignalListener      listener;
            Clock::time_point        since;
        };
        std::map<void*, SSnapCacheEntry> m_snapCache;
        void                      forgetSnap(void* key);
        SP<Render::IFramebuffer>  takeSnapFb(int w, int h, DRMFormat format = DRM_FORMAT_ARGB8888);
        void                      parkSnap(SP<Render::IFramebuffer> fb);

        struct SOutPoolKey {
            int       w      = 0;
            int       h      = 0;
            DRMFormat format = DRM_FORMAT_ARGB8888;
            auto      operator<=>(const SOutPoolKey&) const = default;
        };
        struct SOutBuf {
            SP<Render::IFramebuffer> fb;
            uint64_t                 frame = 0; // the frame it was last handed out in
            Clock::time_point        used;
        };
        std::map<SOutPoolKey, std::vector<SOutBuf>>         m_outPool;
        std::map<DRMFormat, SP<Render::IFramebuffer>>       m_emptyFbs; // persistent 1x1 transparent FBs per DRM format for swallowed draws
        SP<Render::ITexture>                                m_scrimTex; // persistent switcher vignette texture (reused across opens)
        SP<CEventLoopTimer>                                 m_warmTimer;
        std::vector<void*>                                  m_tickKeys; // reusable scratch key list for tick()
        std::vector<SMeshRenderVertex>                      m_scratchV1, m_scratchV2, m_scratchV3, m_scratchQuad; // reusable zero-alloc mesh buffers
        SP<Render::IFramebuffer>  takeOutFb(int reqW, int reqH, DRMFormat format, NColorManagement::PImageDescription desc, int* gotW = nullptr, int* gotH = nullptr);
        SP<Render::IFramebuffer>  takeEmptyFb(Render::CRenderContext& ctx, DRMFormat format, NColorManagement::PImageDescription desc);
        void          warmArm();   // the view closed: a slow timer frees the buffers once they have been idle for `keep_warm` seconds
        void          warmSweep(bool all);
        void          warmShutdown();

        // Rich grab/drag visual effects (dragfx.cpp)
        std::array<SP<Render::ITexture>, 6> m_dragRamps{};
        SP<Render::ITexture>                dragRampTex(int id);
        void                                dragFxTick(SState& s, const PHLWINDOW& w, const CBox& box, bool isDragged, int fxMode, double maxTilt, double dt);
        bool                                dragFxSettled(const SState& s) const;
        Vec2                                dragFxPadding(const SState& s) const;
        void                                dragFxReset(SState& s);
        bool                                dragFxRender(Render::CRenderContext& ctx, SState& s, const PHLWINDOW& w, const PHLMONITOR& mon,
                                                         const SP<Render::ITexture>& tex, const CBox& box, const CBox& inBox,
                                                         const Pose& pose, const Camera& cam, const CBox& ext, const CBox& localExt,
                                                         double scale, CRegion* damage);
        // Layer surfaces (the dock) faded out while the switcher or the overview is up (layers.cpp).
        struct SLayerHide {
            SAnim                sw;     // 0 shown .. 1 hidden, for the switcher
            struct SHeld {
                PHLLSREF ref;
                Vector2D pos;          // resting positionAnimation value
                CBox     geometry;     // resting m_geometry
                Vector2D position;     // resting m_position
                Vector2D slide;        // off-screen slide delta (logical px)
                bool     away = false; // parked far off-screen when fully hidden
            };
            std::vector<SHeld>       held; // the layers we are sliding out
            std::string              swTokRaw, ovTokRaw;
            std::vector<std::string> swToks, ovToks;
            bool                     swTokInit = false, ovTokInit = false;
        } lh;
        void          layerHideTick(const Clock::time_point& now, bool& moving);
        void          layerHideRelease();
        void          ovWarmText(); // the labels the view will draw, rendered before the first frame
        void          swWarmUi();   // static switcher UI & highlight textures, rendered before the first frame
      private:

        std::map<void*, UP<SState>> m_states;
        uint64_t                    m_seq = 0;
        Clock::time_point           m_last = Clock::now();
        double                      m_deskScrollAcc = 0;
        Clock::time_point           m_deskScrollT{};
        Clock::time_point           m_deskSwitchT{};
    };

    inline UP<CManager> g_manager;

    // Ensure off-screen transformer/snapshot FBOs always carry an alpha channel while preserving HDR/10-bit/FP16 precision.
    inline DRMFormat alphaFormatFor(DRMFormat fmt) {
        switch (fmt) {
            case DRM_FORMAT_INVALID:
            case DRM_FORMAT_XRGB8888: return DRM_FORMAT_ARGB8888;
            case DRM_FORMAT_XBGR8888: return DRM_FORMAT_ABGR8888;
            case DRM_FORMAT_XRGB2101010: return DRM_FORMAT_ARGB2101010;
            case DRM_FORMAT_XBGR2101010: return DRM_FORMAT_ABGR2101010;
            case DRM_FORMAT_XBGR16161616F: return DRM_FORMAT_ABGR16161616F;
            case DRM_FORMAT_XRGB16161616F: return DRM_FORMAT_ARGB16161616F;
            default: return fmt;
        }
    }

    // Accent (the active border colour) and background (the theme's) for the box's own drawing.
    struct SBoxPalette {
        CHyprColor accent, bg, fg;
    };
    SBoxPalette boxPalette();

    // transformer.cpp
    void  attachTransformer(const PHLWINDOW& w);
    void  detachTransformer(const PHLWINDOW& w);
    void  attachSwitcherTransformer(const PHLWINDOW& w);
    int   transformerMask(const PHLWINDOW& w);

    // box.cpp
    void  addBoxLate(Render::CRenderContext& ctx);

    // overview.cpp
    void  addOverlay(Render::CRenderContext& ctx, bool backdrop);

    // gesturebind.cpp
    int   luaGesture(lua_State* L);
    int   luaHasGesture(lua_State* L);

    // input.cpp
    void  initInput();
    void  exitInput();
    PHLWINDOW activeWindow();
    PHLWINDOW windowByAddress(const std::string& addr);
}

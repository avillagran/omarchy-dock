#pragma once

#include "vitro.hpp"

#include <hyprland/src/render/WindowRenderPresentation.hpp>

#include <functional>

// Small helpers shared by the switcher's two halves: Sounding (switcher.cpp) and the carousel styles (carousel.cpp).
namespace vitro::swu {
    // Queues a draw at the post-windows stage; `box` is the monitor-local physical-pixel area it touches (for damage).
    // `undiscardable`: keep the pass element even when simplified/empty damage (used for render-phase markers).
    void queue(Render::CRenderContext& ctx, std::function<void(Render::CRenderContext&)> fn, CBox box, bool undiscardable = false);
    bool altHeld();
    bool shiftHeld();
    int  wsNum(const PHLWORKSPACE& ws);
    CBox workArea(const PHLMONITOR& mon);
    Pose lerpPose(const Pose& a, const Pose& b, double t);
    PHLWINDOW windowOf(const PHLWINDOWREF& r);
    // Presentation for drawing a window inside the switcher: clears workspace offset and workspace/move fade-outs so
    // windows moved to another workspace still render visibly, while keeping the window's own active opacity.
    Render::SWindowRenderPresentation swPresentation(const PHLWINDOW& w);
}

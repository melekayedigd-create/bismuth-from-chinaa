#pragma once
#include <Geode/Geode.hpp>
#include <string>

// Connects the renderer in GpuCore.hpp to Geometry Dash.
namespace gpuobjects {
    void capture(PlayLayer* layer, bool moving, bool blocks);          // after the level has loaded
    void clear(PlayLayer* owner);            // nullptr = whoever owns it
    void newFrame(GJBaseGameLayer* layer);   // once per frame, before drawing
    void contextLost(bool stillAlive);       // Android background / foreground
    std::string const& report();             // long text, shown when a level starts
    std::string shortReport();
}

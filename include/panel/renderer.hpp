// OpenGL renderer for the atlas Panel: 3D visualization of telemetry data.

#pragma once

#include <string>
#include <vector>
#include <memory>

struct GLFWwindow;

namespace ariadne::panel {

struct TelemetrySnapshot;

class Renderer {
public:
    Renderer();
    ~Renderer();
    
    // Initialize GLFW window and OpenGL context.
    bool init(int width, int height, const std::string& title);
    
    // Render one frame with the given telemetry snapshot.
    void render(const TelemetrySnapshot& telem);
    
    // Check if the window should close.
    bool should_close() const;
    
    // Swap buffers and poll events.
    void swap_and_poll();
    
    // Get window dimensions.
    int width() const { return width_; }
    int height() const { return height_; }

private:
    GLFWwindow* window_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    double time_ = 0;
    
    // Setup OpenGL state.
    void setup_gl();
    
    // Render the 3D scene.
    void render_scene(const TelemetrySnapshot& telem);
    
    // Render 2D overlay (text, stats).
    void render_overlay(const TelemetrySnapshot& telem);
};

}  // namespace ariadne::panel
// OpenGL renderer implementation: 3D telemetry visualization.

#include "panel/renderer.hpp"
#include "panel/telemetry_client.hpp"
#include <GLFW/glfw3.h>
#include <GL/glu.h>
#include <iostream>
#include <cmath>

namespace ariadne::panel {

Renderer::Renderer() = default;

Renderer::~Renderer() {
    if (window_) {
        glfwDestroyWindow(window_);
    }
    glfwTerminate();
}

bool Renderer::init(int width, int height, const std::string& title) {
    if (!glfwInit()) {
        std::cerr << "Failed to initialize GLFW\n";
        return false;
    }
    
    window_ = glfwCreateWindow(width, height, title.c_str(), nullptr, nullptr);
    if (!window_) {
        std::cerr << "Failed to create GLFW window\n";
        glfwTerminate();
        return false;
    }
    
    glfwMakeContextCurrent(window_);
    glfwSwapInterval(1);  // vsync
    
    width_ = width;
    height_ = height;
    
    setup_gl();
    return true;
}

void Renderer::setup_gl() {
    glViewport(0, 0, width_, height_);
    glEnable(GL_DEPTH_TEST);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);
}

bool Renderer::should_close() const {
    return glfwWindowShouldClose(window_);
}

void Renderer::swap_and_poll() {
    glfwSwapBuffers(window_);
    glfwPollEvents();
    time_ += 0.016;  // ~60 FPS
}

void Renderer::render(const TelemetrySnapshot& telem) {
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    render_scene(telem);
    render_overlay(telem);
}

void Renderer::render_scene(const TelemetrySnapshot& /*telem*/) {
    // Minimal 3D scene: rotating cube to verify OpenGL works.
    // TODO: replace with actual telemetry visualization.
    
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    gluPerspective(45.0, double(width_) / height_, 0.1, 100.0);
    
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glTranslatef(0.0f, 0.0f, -5.0);
    glRotatef(time_ * 50.0f, 1.0f, 1.0f, 0.0f);
    
    glBegin(GL_QUADS);
    // Front
    glColor3f(1, 0, 0);
    glVertex3f(-1, -1, 1); glVertex3f(1, -1, 1); glVertex3f(1, 1, 1); glVertex3f(-1, 1, 1);
    // Back
    glColor3f(0, 1, 0);
    glVertex3f(-1, -1, -1); glVertex3f(1, -1, -1); glVertex3f(1, 1, -1); glVertex3f(-1, 1, -1);
    // Top
    glColor3f(0, 0, 1);
    glVertex3f(-1, 1, -1); glVertex3f(1, 1, -1); glVertex3f(1, 1, 1); glVertex3f(-1, 1, 1);
    // Bottom
    glColor3f(1, 1, 0);
    glVertex3f(-1, -1, -1); glVertex3f(1, -1, -1); glVertex3f(1, -1, 1); glVertex3f(-1, -1, 1);
    // Right
    glColor3f(1, 0, 1);
    glVertex3f(1, -1, -1); glVertex3f(1, 1, -1); glVertex3f(1, 1, 1); glVertex3f(1, -1, 1);
    // Left
    glColor3f(0, 1, 1);
    glVertex3f(-1, -1, -1); glVertex3f(-1, 1, -1); glVertex3f(-1, 1, 1); glVertex3f(-1, -1, 1);
    glEnd();
}

void Renderer::render_overlay(const TelemetrySnapshot& /*telem*/) {
    // TODO: render 2D overlay with text, stats, etc.
    // For now, just a placeholder.
}

}  // namespace ariadne::panel
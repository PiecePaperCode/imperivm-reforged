#pragma once

#include <SDL3/SDL.h>
#include <GLES3/gl3.h>

// Private WebGL implementation of the subset used by the platform renderers.
struct SDL_GPUTexture {
  GLuint name{};
  GLenum external_format{};
  int width{};
  int height{};
  bool is_swapchain{};
};

struct SDL_GPUDevice {
  SDL_Window* window{};
  SDL_GLContext context{};
  SDL_GPUTexture* swapchain{};
  GLuint read_framebuffer{};
  GLuint draw_framebuffer{};
};

struct SDL_GPUCommandBuffer {
  SDL_GPUDevice* device{};
  float vertex_uniform[4]{};
  bool present{};
};

struct SDL_GPUBuffer {
  GLuint name{};
};
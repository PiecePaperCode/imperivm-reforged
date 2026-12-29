#ifdef __EMSCRIPTEN__

#include "web_gpu_internal.hpp"

#include <vector>

struct SDL_GPUTransferBuffer {
  std::vector<Uint8> bytes;
};

struct SDL_GPUCopyPass {
  SDL_GPUDevice* device;
};

struct SDL_GPUFence {};

namespace {

void bind_framebuffer(GLenum target, GLuint framebuffer, const SDL_GPUTexture* texture) {
  glBindFramebuffer(target, texture->is_swapchain ? 0 : framebuffer);
  if (!texture->is_swapchain) {
    glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture->name, 0);
  }
}

}  // namespace

SDL_GPUDevice* SDL_CreateGPUDevice(SDL_GPUShaderFormat, bool, const char*) {
  return new SDL_GPUDevice{};
}

void SDL_DestroyGPUDevice(SDL_GPUDevice* device) { delete device; }

bool SDL_ClaimWindowForGPUDevice(SDL_GPUDevice* device, SDL_Window* window) {
  device->context = SDL_GL_CreateContext(window);
  if (device->context == nullptr) return false;
  device->window = window;
  device->swapchain = new SDL_GPUTexture{0, GL_RGBA, 0, 0, true};
  glGenFramebuffers(1, &device->read_framebuffer);
  glGenFramebuffers(1, &device->draw_framebuffer);
  return true;
}

void SDL_ReleaseWindowFromGPUDevice(SDL_GPUDevice* device, SDL_Window*) {
  if (device->context == nullptr) return;
  glDeleteFramebuffers(1, &device->read_framebuffer);
  glDeleteFramebuffers(1, &device->draw_framebuffer);
  delete device->swapchain;
  device->swapchain = nullptr;
  SDL_GL_DestroyContext(device->context);
  device->context = nullptr;
  device->window = nullptr;
}

const char* SDL_GetGPUDeviceDriver(SDL_GPUDevice*) { return "webgl2"; }

SDL_GPUShaderFormat SDL_GetGPUShaderFormats(SDL_GPUDevice*) { return SDL_GPU_SHADERFORMAT_SPIRV; }

bool SDL_WindowSupportsGPUPresentMode(SDL_GPUDevice*, SDL_Window*, SDL_GPUPresentMode mode) {
  return mode == SDL_GPU_PRESENTMODE_VSYNC;
}

bool SDL_SetGPUSwapchainParameters(SDL_GPUDevice*, SDL_Window*, SDL_GPUSwapchainComposition,
                                  SDL_GPUPresentMode) {
  return true;
}

SDL_GPUTextureFormat SDL_GetGPUSwapchainTextureFormat(SDL_GPUDevice*, SDL_Window*) {
  return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
}

bool SDL_WaitForGPUIdle(SDL_GPUDevice*) { return true; }

SDL_GPUCommandBuffer* SDL_AcquireGPUCommandBuffer(SDL_GPUDevice* device) {
  if (device->context != nullptr) return new SDL_GPUCommandBuffer{device};
  SDL_SetError("WebGL requires a claimed canvas");
  return nullptr;
}

bool SDL_WaitAndAcquireGPUSwapchainTexture(SDL_GPUCommandBuffer* commands, SDL_Window* window,
                                           SDL_GPUTexture** texture, Uint32* width, Uint32* height) {
  auto* swapchain = commands->device->swapchain;
  if (!SDL_GetWindowSizeInPixels(window, &swapchain->width, &swapchain->height)) return false;
  *width = static_cast<Uint32>(swapchain->width);
  *height = static_cast<Uint32>(swapchain->height);
  commands->present = *width != 0 && *height != 0;
  *texture = commands->present ? swapchain : nullptr;
  return true;
}

bool SDL_CancelGPUCommandBuffer(SDL_GPUCommandBuffer* commands) {
  delete commands;
  return true;
}

bool SDL_SubmitGPUCommandBuffer(SDL_GPUCommandBuffer* commands) {
  const bool ok = !commands->present || SDL_GL_SwapWindow(commands->device->window);
  delete commands;
  return ok;
}

SDL_GPUFence* SDL_SubmitGPUCommandBufferAndAcquireFence(SDL_GPUCommandBuffer* commands) {
  // In this subset downloads are synchronous glReadPixels calls.
  return SDL_SubmitGPUCommandBuffer(commands) ? new SDL_GPUFence{} : nullptr;
}

bool SDL_WaitForGPUFences(SDL_GPUDevice*, bool, SDL_GPUFence* const*, Uint32) { return true; }

void SDL_ReleaseGPUFence(SDL_GPUDevice*, SDL_GPUFence* fence) { delete fence; }

SDL_GPUTexture* SDL_CreateGPUTexture(SDL_GPUDevice*, const SDL_GPUTextureCreateInfo* info) {
  const auto fail = [] {
    SDL_SetError("unsupported WebGL texture allocation");
    return static_cast<SDL_GPUTexture*>(nullptr);
  };
  if (info->type != SDL_GPU_TEXTURETYPE_2D || info->num_levels != 1 ||
      info->layer_count_or_depth != 1) return fail();
  GLenum internal_format;
  GLenum external_format;
  if (info->format == SDL_GPU_TEXTUREFORMAT_R8_UNORM) {
    internal_format = GL_R8;
    external_format = GL_RED;
  } else if (info->format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) {
    internal_format = GL_RGBA8;
    external_format = GL_RGBA;
  } else {
    return fail();
  }
  auto* texture = new SDL_GPUTexture{0, external_format, static_cast<int>(info->width),
                                     static_cast<int>(info->height), false};
  glGenTextures(1, &texture->name);
  glBindTexture(GL_TEXTURE_2D, texture->name);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, texture->width, texture->height);
  if (glGetError() != GL_NO_ERROR) {
    SDL_ReleaseGPUTexture(nullptr, texture);
    return fail();
  }
  return texture;
}

void SDL_ReleaseGPUTexture(SDL_GPUDevice*, SDL_GPUTexture* texture) {
  glDeleteTextures(1, &texture->name);
  delete texture;
}

SDL_GPUTransferBuffer* SDL_CreateGPUTransferBuffer(SDL_GPUDevice*,
                                                  const SDL_GPUTransferBufferCreateInfo* info) {
  return new SDL_GPUTransferBuffer{std::vector<Uint8>(info->size)};
}

void* SDL_MapGPUTransferBuffer(SDL_GPUDevice*, SDL_GPUTransferBuffer* transfer, bool) {
  return transfer->bytes.data();
}

void SDL_UnmapGPUTransferBuffer(SDL_GPUDevice*, SDL_GPUTransferBuffer*) {}

void SDL_ReleaseGPUTransferBuffer(SDL_GPUDevice*, SDL_GPUTransferBuffer* transfer) { delete transfer; }

SDL_GPUCopyPass* SDL_BeginGPUCopyPass(SDL_GPUCommandBuffer* commands) {
  return new SDL_GPUCopyPass{commands->device};
}

void SDL_EndGPUCopyPass(SDL_GPUCopyPass* pass) { delete pass; }

void SDL_UploadToGPUBuffer(SDL_GPUCopyPass*, const SDL_GPUTransferBufferLocation* source,
                           const SDL_GPUBufferRegion* destination, bool) {
  glBindBuffer(GL_ARRAY_BUFFER, destination->buffer->name);
  glBufferSubData(GL_ARRAY_BUFFER, destination->offset, destination->size,
                  source->transfer_buffer->bytes.data() + source->offset);
}

void SDL_UploadToGPUTexture(SDL_GPUCopyPass*, const SDL_GPUTextureTransferInfo* source,
                            const SDL_GPUTextureRegion* destination, bool) {
  const auto* texture = destination->texture;
  glBindTexture(GL_TEXTURE_2D, texture->name);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, source->pixels_per_row);
  glTexSubImage2D(GL_TEXTURE_2D, 0, destination->x, destination->y, destination->w,
                  destination->h, texture->external_format, GL_UNSIGNED_BYTE,
                  source->transfer_buffer->bytes.data() + source->offset);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

void SDL_DownloadFromGPUTexture(SDL_GPUCopyPass* pass, const SDL_GPUTextureRegion* source,
                                const SDL_GPUTextureTransferInfo* destination) {
  bind_framebuffer(GL_READ_FRAMEBUFFER, pass->device->read_framebuffer, source->texture);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glPixelStorei(GL_PACK_ROW_LENGTH, destination->pixels_per_row);
  glReadPixels(source->x, source->y, source->w, source->h, GL_RGBA, GL_UNSIGNED_BYTE,
               destination->transfer_buffer->bytes.data() + destination->offset);
  glPixelStorei(GL_PACK_ROW_LENGTH, 0);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

void SDL_BlitGPUTexture(SDL_GPUCommandBuffer* commands, const SDL_GPUBlitInfo* info) {
  const auto& src = info->source;
  const auto& dst = info->destination;
  bind_framebuffer(GL_READ_FRAMEBUFFER, commands->device->read_framebuffer, src.texture);
  bind_framebuffer(GL_DRAW_FRAMEBUFFER, commands->device->draw_framebuffer, dst.texture);
  // Uploaded rows and offscreen targets put logical y=0 at GL y=0. The
  // browser presents the default framebuffer with the opposite convention.
  const int y0 = dst.texture->is_swapchain ? dst.texture->height - static_cast<int>(dst.y)
                                          : static_cast<int>(dst.y);
  const int y1 = dst.texture->is_swapchain ? y0 - static_cast<int>(dst.h)
                                          : y0 + static_cast<int>(dst.h);
  glDisable(GL_SCISSOR_TEST);
  glBlitFramebuffer(src.x, src.y, src.x + src.w, src.y + src.h, dst.x, y0, dst.x + dst.w, y1,
                    GL_COLOR_BUFFER_BIT, info->filter == SDL_GPU_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

#endif
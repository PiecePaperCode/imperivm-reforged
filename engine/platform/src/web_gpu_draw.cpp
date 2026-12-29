#ifdef __EMSCRIPTEN__

#include "web_gpu_internal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

struct SDL_GPUShader {
  GLuint name;
};

struct SDL_GPUSampler {
  GLuint name;
};

struct SDL_GPUGraphicsPipeline {
  GLuint program{};
  GLuint vao{};
  GLuint quad{};
  GLint viewport{};
  GLsizei stride{};
  std::array<SDL_GPUVertexAttribute, 4> attributes{};
  Uint32 attribute_count{};
  SDL_GPUColorTargetBlendState blend{};
};

struct SDL_GPURenderPass {
  SDL_GPUCommandBuffer* commands;
  GLuint framebuffer;
  bool swapchain;
  SDL_GPUStoreOp store_op;
  SDL_GPUGraphicsPipeline* pipeline{};
  SDL_GPUBufferBinding vertices{};
};

namespace {

// The instance attributes match sprite.vert.glsl. WebGL requires at least
// one enabled per-vertex attribute; feed the quad corners rather than using
// gl_VertexID with only per-instance attributes.
constexpr float kQuad[] = {0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1};
constexpr GLuint kCornerAttribute = 4;
constexpr Uint32 kQuadVertices = 6;
constexpr Uint32 kTextureUnits = 2;

constexpr char kVertexSource[] = R"glsl(#version 300 es
precision highp float;

layout(location = 0) in vec4 i_dst;
layout(location = 1) in vec4 i_src;
layout(location = 2) in vec4 i_modulate;
layout(location = 3) in float i_palette;
layout(location = 4) in vec2 i_corner;
uniform vec3 u_viewport;

out vec2 v_uv;
out vec4 v_modulate;
out float v_palette;

void main() {
    vec2 pixel = i_dst.xy + i_corner * i_dst.zw;
    gl_Position = vec4(pixel * u_viewport.xy + vec2(-1.0, u_viewport.z), 0.0, 1.0);
    v_uv = mix(i_src.xy, i_src.zw, i_corner);
    v_modulate = i_modulate;
    v_palette = i_palette;
}
)glsl";

constexpr char kSpriteSource[] = R"glsl(#version 300 es
precision highp float;

uniform highp sampler2D u_image;
uniform highp sampler2D u_palette;
in vec2 v_uv;
in vec4 v_modulate;
in float v_palette;
out vec4 o_color;

void main() {
    float index = texture(u_image, v_uv).r;
    float lookup = (index * 255.0 + 0.5) / 256.0;
    o_color = texture(u_palette, vec2(lookup, v_palette)) * v_modulate;
    if (o_color.a <= 0.0) discard;
}
)glsl";

constexpr char kLayerSource[] = R"glsl(#version 300 es
precision highp float;

uniform highp sampler2D u_image;
in vec2 v_uv;
in vec4 v_modulate;
out vec4 o_color;

void main() {
    o_color = texture(u_image, v_uv) * v_modulate;
    if (o_color.a <= 0.0) discard;
}
)glsl";

GLint sampler_filter(SDL_GPUFilter filter) {
  return filter == SDL_GPU_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
}

GLint sampler_wrap(SDL_GPUSamplerAddressMode mode) {
  switch (mode) {
    case SDL_GPU_SAMPLERADDRESSMODE_REPEAT: return GL_REPEAT;
    case SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT: return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;
  }
}

GLint attribute_size(SDL_GPUVertexElementFormat format) {
  switch (format) {
    case SDL_GPU_VERTEXELEMENTFORMAT_FLOAT: return 1;
    case SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2: return 2;
    case SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3: return 3;
    case SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4: return 4;
    default: return 0;
  }
}

bool supported_blend(const SDL_GPUColorTargetBlendState& blend) {
  return !blend.enable_blend ||
         (blend.src_color_blendfactor == SDL_GPU_BLENDFACTOR_SRC_ALPHA &&
          blend.dst_color_blendfactor == SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA &&
          blend.color_blend_op == SDL_GPU_BLENDOP_ADD &&
          blend.src_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ONE &&
          blend.dst_alpha_blendfactor == SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA &&
          blend.alpha_blend_op == SDL_GPU_BLENDOP_ADD);
}

GLuint create_vertex_buffer(GLsizeiptr size, const void* data, GLenum usage) {
  GLuint name = 0;
  glGenBuffers(1, &name);
  if (name != 0) {
    glBindBuffer(GL_ARRAY_BUFFER, name);
    glBufferData(GL_ARRAY_BUFFER, size, data, usage);
    GLint actual_size = 0;
    glGetBufferParameteriv(GL_ARRAY_BUFFER, GL_BUFFER_SIZE, &actual_size);
    if (actual_size == size) return name;
    glDeleteBuffers(1, &name);
  }
  SDL_SetError("WebGL2 could not allocate a vertex buffer");
  return 0;
}

}  // namespace

extern "C" {

SDL_GPUShader* SDLCALL SDL_CreateGPUShader(SDL_GPUDevice*, const SDL_GPUShaderCreateInfo* info) {
  // The native renderers still pass their packaged shaders. Select the
  // equivalent GLSL ES stage using their SDL resource counts, not the bytes.
  const char* source = nullptr;
  GLenum type = GL_VERTEX_SHADER;
  if (info->stage == SDL_GPU_SHADERSTAGE_VERTEX && info->num_samplers == 0) {
    source = kVertexSource;
  } else if (info->stage == SDL_GPU_SHADERSTAGE_FRAGMENT) {
    type = GL_FRAGMENT_SHADER;
    if (info->num_samplers == 1) source = kLayerSource;
    if (info->num_samplers == 2) source = kSpriteSource;
  }
  if (source == nullptr) {
    SDL_SetError("Unsupported WebGL2 shader stage or sampler count");
    return nullptr;
  }

  const GLuint shader = glCreateShader(type);
  if (shader == 0) {
    SDL_SetError("WebGL2 could not create a shader");
    return nullptr;
  }
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (!compiled) {
    char log[1024]{};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    glDeleteShader(shader);
    SDL_SetError("WebGL2 shader compilation failed: %s", log);
    return nullptr;
  }
  return new SDL_GPUShader{shader};
}

void SDLCALL SDL_ReleaseGPUShader(SDL_GPUDevice*, SDL_GPUShader* shader) {
  if (shader == nullptr) return;
  glDeleteShader(shader->name);
  delete shader;
}

SDL_GPUSampler* SDLCALL SDL_CreateGPUSampler(SDL_GPUDevice*, const SDL_GPUSamplerCreateInfo* info) {
  GLuint sampler = 0;
  glGenSamplers(1, &sampler);
  if (sampler == 0) {
    SDL_SetError("WebGL2 could not create a sampler");
    return nullptr;
  }
  // All engine draw textures have only the base level.
  glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, sampler_filter(info->min_filter));
  glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, sampler_filter(info->mag_filter));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, sampler_wrap(info->address_mode_u));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, sampler_wrap(info->address_mode_v));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, sampler_wrap(info->address_mode_w));
  return new SDL_GPUSampler{sampler};
}

void SDLCALL SDL_ReleaseGPUSampler(SDL_GPUDevice*, SDL_GPUSampler* sampler) {
  if (sampler == nullptr) return;
  glDeleteSamplers(1, &sampler->name);
  delete sampler;
}

SDL_GPUBuffer* SDLCALL SDL_CreateGPUBuffer(SDL_GPUDevice*, const SDL_GPUBufferCreateInfo* info) {
  if (info->usage != SDL_GPU_BUFFERUSAGE_VERTEX || info->size == 0 ||
      info->size > static_cast<Uint32>(std::numeric_limits<GLint>::max())) {
    SDL_SetError("Unsupported WebGL2 buffer usage or size");
    return nullptr;
  }
  const GLuint buffer = create_vertex_buffer(info->size, nullptr, GL_DYNAMIC_DRAW);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  if (buffer == 0) return nullptr;
  return new SDL_GPUBuffer{buffer};
}

void SDLCALL SDL_ReleaseGPUBuffer(SDL_GPUDevice*, SDL_GPUBuffer* buffer) {
  if (buffer == nullptr) return;
  glDeleteBuffers(1, &buffer->name);
  delete buffer;
}

SDL_GPUGraphicsPipeline* SDLCALL SDL_CreateGPUGraphicsPipeline(
    SDL_GPUDevice*, const SDL_GPUGraphicsPipelineCreateInfo* info) {
  const auto& input = info->vertex_input_state;
  const auto& targets = info->target_info;
  if (info->primitive_type != SDL_GPU_PRIMITIVETYPE_TRIANGLELIST ||
      info->rasterizer_state.fill_mode != SDL_GPU_FILLMODE_FILL ||
      info->rasterizer_state.cull_mode != SDL_GPU_CULLMODE_NONE ||
      targets.has_depth_stencil_target || targets.num_color_targets != 1 ||
      !supported_blend(targets.color_target_descriptions[0].blend_state) ||
      input.num_vertex_buffers != 1 || input.num_vertex_attributes > kCornerAttribute) {
    SDL_SetError("Unsupported WebGL2 graphics pipeline state");
    return nullptr;
  }
  const auto& stream = input.vertex_buffer_descriptions[0];
  if (stream.slot != 0 || stream.input_rate != SDL_GPU_VERTEXINPUTRATE_INSTANCE ||
      stream.pitch == 0 || stream.pitch > 255 || stream.pitch % sizeof(float) != 0) {
    SDL_SetError("Unsupported WebGL2 instance stream layout");
    return nullptr;
  }
  for (Uint32 i = 0; i < input.num_vertex_attributes; ++i) {
    const auto& attr = input.vertex_attributes[i];
    const GLint count = attribute_size(attr.format);
    if (attr.location >= kCornerAttribute || attr.buffer_slot != 0 || count == 0 ||
        attr.offset % sizeof(float) != 0 || attr.offset > stream.pitch ||
        count * sizeof(float) > stream.pitch - attr.offset) {
      SDL_SetError("Unsupported WebGL2 vertex attribute layout");
      return nullptr;
    }
  }

  const GLuint program = glCreateProgram();
  if (program == 0) {
    SDL_SetError("WebGL2 could not create a program");
    return nullptr;
  }
  glAttachShader(program, info->vertex_shader->name);
  glAttachShader(program, info->fragment_shader->name);
  glLinkProgram(program);
  glDetachShader(program, info->vertex_shader->name);
  glDetachShader(program, info->fragment_shader->name);
  GLint linked = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    char log[1024]{};
    glGetProgramInfoLog(program, sizeof(log), nullptr, log);
    glDeleteProgram(program);
    SDL_SetError("WebGL2 program linking failed: %s", log);
    return nullptr;
  }

  GLuint vao = 0;
  glGenVertexArrays(1, &vao);
  if (vao == 0) {
    glDeleteProgram(program);
    SDL_SetError("WebGL2 could not create a vertex array");
    return nullptr;
  }
  const GLuint quad = create_vertex_buffer(sizeof(kQuad), kQuad, GL_STATIC_DRAW);
  if (quad == 0) {
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(program);
    return nullptr;
  }
  glBindVertexArray(vao);
  glEnableVertexAttribArray(kCornerAttribute);
  glVertexAttribPointer(kCornerAttribute, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  glUseProgram(program);
  glUniform1i(glGetUniformLocation(program, "u_image"), 0);
  const GLint palette = glGetUniformLocation(program, "u_palette");
  if (palette >= 0) glUniform1i(palette, 1);
  glUseProgram(0);

  auto* pipeline = new SDL_GPUGraphicsPipeline{};
  pipeline->program = program;
  pipeline->vao = vao;
  pipeline->quad = quad;
  pipeline->viewport = glGetUniformLocation(program, "u_viewport");
  pipeline->stride = static_cast<GLsizei>(stream.pitch);
  pipeline->attribute_count = input.num_vertex_attributes;
  for (Uint32 i = 0; i < pipeline->attribute_count; ++i) {
    pipeline->attributes[i] = input.vertex_attributes[i];
  }
  pipeline->blend = targets.color_target_descriptions[0].blend_state;
  return pipeline;
}

void SDLCALL SDL_ReleaseGPUGraphicsPipeline(SDL_GPUDevice*, SDL_GPUGraphicsPipeline* pipeline) {
  if (pipeline == nullptr) return;
  glDeleteVertexArrays(1, &pipeline->vao);
  glDeleteBuffers(1, &pipeline->quad);
  glDeleteProgram(pipeline->program);
  delete pipeline;
}

SDL_GPURenderPass* SDLCALL SDL_BeginGPURenderPass(
    SDL_GPUCommandBuffer* commands, const SDL_GPUColorTargetInfo* colors, Uint32 num_colors,
    const SDL_GPUDepthStencilTargetInfo* depth) {
  if (num_colors != 1 || depth != nullptr || colors[0].texture == nullptr ||
      colors[0].mip_level != 0 || colors[0].layer_or_depth_plane != 0 ||
      (colors[0].store_op != SDL_GPU_STOREOP_STORE &&
       colors[0].store_op != SDL_GPU_STOREOP_DONT_CARE)) {
    SDL_SetError("Unsupported WebGL2 render pass attachments");
    return nullptr;
  }
  const auto& color = colors[0];
  const auto& target = *color.texture;
  GLuint framebuffer = 0;
  if (target.is_swapchain) {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  } else {
    glGenFramebuffers(1, &framebuffer);
    if (framebuffer == 0) {
      SDL_SetError("WebGL2 could not create a render framebuffer");
      return nullptr;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           target.name, 0);
    const GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
      glDeleteFramebuffers(1, &framebuffer);
      SDL_SetError("WebGL2 render framebuffer incomplete: 0x%x", status);
      return nullptr;
    }
  }
  glViewport(0, 0, target.width, target.height);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  if (color.load_op == SDL_GPU_LOADOP_CLEAR) {
    glClearColor(color.clear_color.r, color.clear_color.g, color.clear_color.b,
                 color.clear_color.a);
    glClear(GL_COLOR_BUFFER_BIT);
  } else if (color.load_op == SDL_GPU_LOADOP_DONT_CARE && framebuffer != 0) {
    const GLenum attachment = GL_COLOR_ATTACHMENT0;
    glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &attachment);
  }
  return new SDL_GPURenderPass{commands, framebuffer, target.is_swapchain, color.store_op};
}

void SDLCALL SDL_EndGPURenderPass(SDL_GPURenderPass* pass) {
  if (pass->framebuffer != 0 && pass->store_op == SDL_GPU_STOREOP_DONT_CARE) {
    const GLenum attachment = GL_COLOR_ATTACHMENT0;
    glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &attachment);
  }
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  if (pass->framebuffer != 0) glDeleteFramebuffers(1, &pass->framebuffer);
  glUseProgram(0);
  glBindVertexArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glActiveTexture(GL_TEXTURE0);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  delete pass;
}

void SDLCALL SDL_BindGPUGraphicsPipeline(SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline) {
  pass->pipeline = pipeline;
  glUseProgram(pipeline->program);
  glBindVertexArray(pipeline->vao);
  const auto& blend = pipeline->blend;
  if (blend.enable_blend) {
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  } else {
    glDisable(GL_BLEND);
  }
  const auto mask = blend.color_write_mask;
  glColorMask(!blend.enable_color_write_mask || (mask & SDL_GPU_COLORCOMPONENT_R),
              !blend.enable_color_write_mask || (mask & SDL_GPU_COLORCOMPONENT_G),
              !blend.enable_color_write_mask || (mask & SDL_GPU_COLORCOMPONENT_B),
              !blend.enable_color_write_mask || (mask & SDL_GPU_COLORCOMPONENT_A));
}

void SDLCALL SDL_BindGPUVertexBuffers(SDL_GPURenderPass* pass, Uint32 first_slot,
                                    const SDL_GPUBufferBinding* bindings, Uint32 num_bindings) {
  if (num_bindings == 0) return;
  if (first_slot != 0 || num_bindings != 1) {
    SDL_SetError("WebGL2 draws require one instance buffer in slot zero");
    return;
  }
  pass->vertices = bindings[0];
}

void SDLCALL SDL_BindGPUFragmentSamplers(SDL_GPURenderPass*, Uint32 first_slot,
                                       const SDL_GPUTextureSamplerBinding* bindings,
                                       Uint32 num_bindings) {
  if (first_slot > kTextureUnits || num_bindings > kTextureUnits - first_slot) {
    SDL_SetError("Unsupported WebGL2 fragment sampler slots");
    return;
  }
  for (Uint32 i = 0; i < num_bindings; ++i) {
    const GLuint unit = first_slot + i;
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, bindings[i].texture->name);
    glBindSampler(unit, bindings[i].sampler->name);
  }
}

void SDLCALL SDL_PushGPUVertexUniformData(SDL_GPUCommandBuffer* commands, Uint32 slot,
                                        const void* data, Uint32 length) {
  if (slot != 0 || length > sizeof(commands->vertex_uniform)) {
    SDL_SetError("Unsupported WebGL2 vertex uniform slot or size");
    return;
  }
  if (length != 0) std::memcpy(commands->vertex_uniform, data, length);
}

void SDLCALL SDL_DrawGPUPrimitives(SDL_GPURenderPass* pass, Uint32 num_vertices, Uint32 num_instances,
                                 Uint32 first_vertex, Uint32 first_instance) {
  if (num_vertices == 0 || num_instances == 0) return;
  const auto* pipeline = pass->pipeline;
  if (pipeline == nullptr || pass->vertices.buffer == nullptr || first_vertex >= kQuadVertices ||
      num_vertices > kQuadVertices - first_vertex ||
      num_instances > static_cast<Uint32>(std::numeric_limits<GLsizei>::max())) {
    SDL_SetError("Invalid WebGL2 instanced quad draw");
    return;
  }

  const auto& uniform = pass->commands->vertex_uniform;
  // Uploads place the logical top row at GL row zero. Offscreen drawing
  // follows that convention; only the canvas has its top at GL's last row.
  const float y_direction = pass->swapchain ? 1.0F : -1.0F;
  glUniform3f(pipeline->viewport, uniform[0], uniform[1] * y_direction, y_direction);

  const auto offset = static_cast<std::uint64_t>(pass->vertices.offset) +
                      static_cast<std::uint64_t>(first_instance) * pipeline->stride;
  if (offset > static_cast<std::uint64_t>(std::numeric_limits<GLint>::max() - pipeline->stride)) {
    SDL_SetError("WebGL2 instance buffer offset is too large");
    return;
  }
  glBindBuffer(GL_ARRAY_BUFFER, pass->vertices.buffer->name);
  for (Uint32 i = 0; i < pipeline->attribute_count; ++i) {
    const auto& attr = pipeline->attributes[i];
    const auto pointer = static_cast<std::uintptr_t>(offset + attr.offset);
    glEnableVertexAttribArray(attr.location);
    glVertexAttribPointer(attr.location, attribute_size(attr.format), GL_FLOAT, GL_FALSE,
                          pipeline->stride, reinterpret_cast<const void*>(pointer));
    glVertexAttribDivisor(attr.location, 1);
  }
  glDrawArraysInstanced(GL_TRIANGLES, first_vertex, num_vertices, num_instances);
}

}  // extern "C"

#endif  // __EMSCRIPTEN__
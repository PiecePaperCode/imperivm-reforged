# imperivm_platform owns everything core is forbidden to touch: windowing,
# input, the audio device, the GPU, the clock, and the filesystem. It depends
# on core, and on engine/sound for the mixer the device plays;
# core must never depend on it.

file(GLOB_RECURSE IMPERIVM_PLATFORM_SOURCES CONFIGURE_DEPENDS src/*.cpp)

add_library(imperivm_platform STATIC ${IMPERIVM_PLATFORM_SOURCES})
target_include_directories(imperivm_platform PUBLIC include)
target_link_libraries(imperivm_platform PUBLIC imperivm_core imperivm_sound)

if(EMSCRIPTEN)
  # Emscripten ships its own SDL; ask for the version that matches.
  target_compile_options(imperivm_platform PUBLIC "-sUSE_SDL=3")
  target_link_options(imperivm_platform PUBLIC "-sUSE_SDL=3" "-sMIN_WEBGL_VERSION=2" "-sMAX_WEBGL_VERSION=2")
  # Route only the platform library's GPU calls to our WebGL2 implementation.
  # SDL itself retains its normal symbols for windowing, input, and audio.
  foreach(call IN ITEMS CreateGPUDevice ClaimWindowForGPUDevice WindowSupportsGPUPresentMode
      SetGPUSwapchainParameters GetGPUDeviceDriver WaitForGPUIdle ReleaseWindowFromGPUDevice
      DestroyGPUDevice GetGPUSwapchainTextureFormat AcquireGPUCommandBuffer
      WaitAndAcquireGPUSwapchainTexture CancelGPUCommandBuffer SubmitGPUCommandBuffer
      SubmitGPUCommandBufferAndAcquireFence WaitForGPUFences ReleaseGPUFence GetGPUShaderFormats
      CreateGPUTexture ReleaseGPUTexture BlitGPUTexture CreateGPUTransferBuffer
      MapGPUTransferBuffer UnmapGPUTransferBuffer ReleaseGPUTransferBuffer BeginGPUCopyPass
      EndGPUCopyPass UploadToGPUBuffer UploadToGPUTexture DownloadFromGPUTexture
      CreateGPUShader ReleaseGPUShader CreateGPUGraphicsPipeline ReleaseGPUGraphicsPipeline
      CreateGPUSampler ReleaseGPUSampler CreateGPUBuffer ReleaseGPUBuffer BeginGPURenderPass
      EndGPURenderPass BindGPUGraphicsPipeline BindGPUVertexBuffers BindGPUFragmentSamplers
      PushGPUVertexUniformData DrawGPUPrimitives)
    target_compile_definitions(imperivm_platform PRIVATE "SDL_${call}=ImperivmWeb_${call}")
  endforeach()
else()
  find_package(SDL3 CONFIG REQUIRED)
  target_link_libraries(imperivm_platform PUBLIC SDL3::SDL3)
endif()

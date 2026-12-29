add_executable(imperivm main.cpp)
target_link_libraries(imperivm PRIVATE imperivm_platform imperivm_gamedata)
if(NOT EMSCRIPTEN)
  find_package(Threads REQUIRED)
  target_link_libraries(imperivm PRIVATE Threads::Threads)
endif()


set(IMPERIVM_DEPLOY_BINARY "" CACHE FILEPATH "Copy the native executable here after linking")
if(NOT EMSCRIPTEN AND IMPERIVM_DEPLOY_BINARY)
  # Replace the installed file atomically so a running copy can finish playing.
  add_custom_command(TARGET imperivm POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:imperivm>" "${IMPERIVM_DEPLOY_BINARY}.new"
    COMMAND "${CMAKE_COMMAND}" -E rename "${IMPERIVM_DEPLOY_BINARY}.new" "${IMPERIVM_DEPLOY_BINARY}"
    COMMENT "Deploying the native Imperivm executable"
    VERBATIM)
endif()

# The socket, for --host and --join. Not on the web, which has no UDP.
if(TARGET imperivm_net)
  target_link_libraries(imperivm PRIVATE imperivm_net)
  target_compile_definitions(imperivm PRIVATE IMPERIVM_HAVE_NET=1)
endif()

if(EMSCRIPTEN)
  set(IMPERIVM_WEB_GAME_DIR "" CACHE PATH "Private installation to preload at /game (optional)")
  set(IMPERIVM_WEB_ARGS "[]" CACHE STRING "Additional browser main() arguments as a JSON array of strings")

  set_target_properties(imperivm PROPERTIES SUFFIX ".html")
  set(web_shell "${CMAKE_CURRENT_SOURCE_DIR}/web_shell.html")
  target_link_options(imperivm PRIVATE "SHELL:--shell-file \"${web_shell}\"")
  target_link_options(imperivm PRIVATE
    "-sALLOW_MEMORY_GROWTH=1"
    "-sEXPORTED_RUNTIME_METHODS=FS")

  string(JSON web_args_type ERROR_VARIABLE web_args_error TYPE "${IMPERIVM_WEB_ARGS}")
  if(NOT web_args_type STREQUAL "ARRAY")
    message(FATAL_ERROR "IMPERIVM_WEB_ARGS must be a JSON array of strings")
  endif()
  string(JSON web_arg_count LENGTH "${IMPERIVM_WEB_ARGS}")
  set(web_arg_index 0)
  while(web_arg_index LESS web_arg_count)
    string(JSON web_arg_type TYPE "${IMPERIVM_WEB_ARGS}" ${web_arg_index})
    if(NOT web_arg_type STREQUAL "STRING")
      message(FATAL_ERROR "IMPERIVM_WEB_ARGS[${web_arg_index}] must be a string")
    endif()
    math(EXPR web_arg_index "${web_arg_index} + 1")
  endwhile()

  set(web_game_args "[]")
  if(NOT IMPERIVM_WEB_GAME_DIR STREQUAL "")
    file(REAL_PATH "${IMPERIVM_WEB_GAME_DIR}" web_game_dir BASE_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(NOT IS_DIRECTORY "${web_game_dir}" OR web_game_dir STREQUAL "/")
      message(FATAL_ERROR "IMPERIVM_WEB_GAME_DIR must point to a private game directory, not a filesystem root")
    endif()
    if(web_game_dir MATCHES "[@;\"\\\\]")
      message(FATAL_ERROR "IMPERIVM_WEB_GAME_DIR must not contain @, semicolons, quotes or backslashes")
    endif()
    file(GLOB_RECURSE web_game_files LIST_DIRECTORIES false CONFIGURE_DEPENDS "${web_game_dir}/*")
    if(NOT web_game_files)
      message(FATAL_ERROR "IMPERIVM_WEB_GAME_DIR contains no files")
    endif()

    # The manifest also makes removals trigger relinking, not just edits and additions.
    set(web_game_manifest "${CMAKE_CURRENT_BINARY_DIR}/web-game-inputs.txt")
    file(CONFIGURE OUTPUT "${web_game_manifest}" CONTENT "${web_game_files}\n" @ONLY)
    set_property(TARGET imperivm APPEND PROPERTY LINK_DEPENDS "${web_game_manifest}" ${web_game_files})
    target_link_options(imperivm PRIVATE "SHELL:--preload-file \"${web_game_dir}@/game\"")
    set(web_game_args "[\"--game\", \"/game\"]")
  endif()

  # pre-js runs before Emscripten reads Module.arguments and calls main().
  set(web_pre_js "${CMAKE_CURRENT_BINARY_DIR}/web-arguments.js")
  file(CONFIGURE OUTPUT "${web_pre_js}" CONTENT
    "Module['arguments'] = @web_game_args@.concat(@IMPERIVM_WEB_ARGS@, Module['arguments'] || []);\n"
    @ONLY)
  set_property(TARGET imperivm APPEND PROPERTY LINK_DEPENDS "${web_pre_js}" "${web_shell}")
  target_link_options(imperivm PRIVATE "SHELL:--pre-js \"${web_pre_js}\"")
endif()

#.rst:
# FindLibplacebo
# --------------
# Builds the libplacebo library from the configured git repository
#
# This will define the following target:
#
#   ${APP_NAME_LC}::Libplacebo - The libplacebo library
#   LIBRARY::Libplacebo - ALIAS target for the libplacebo library

if(NOT TARGET ${APP_NAME_LC}::${CMAKE_FIND_PACKAGE_NAME})

  include(cmake/scripts/common/ModuleHelpers.cmake)

  set(LIBPLACEBO_GIT_REPOSITORY "https://github.com/rishab9706/libplacebo.git")
  set(LIBPLACEBO_GIT_TAG "develop")

  macro(buildmacroLibplacebo)
    # Build tools
    find_package(Meson REQUIRED)
    find_package(Ninja REQUIRED)

    set(${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_libType static)

    if(WIN32 OR WINDOWS_STORE)
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_EXTRA_ARGS -Dd3d11=enabled
                                                               -Dopengl=disabled)
      create_module_dev_env()
    else()
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_EXTRA_ARGS -Dopengl=enabled
                                                               -Dd3d11=disabled)
    endif()

    if(CMAKE_CROSSCOMPILING)
      # generate meson cross file for build target
      generate_mesoncrossfile()

      if(EXISTS ${DEPENDS_PATH}/share/${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}-cross-file.meson)
        set(${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}_CROSS_FILE --cross-file=${DEPENDS_PATH}/share/${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}-cross-file.meson)
      elseif(EXISTS ${DEPENDS_PATH}/share/cross-file.meson)
        set(${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}_CROSS_FILE --cross-file=${DEPENDS_PATH}/share/cross-file.meson)
      endif()
    endif()

    set(_meson_env ${CMAKE_COMMAND} -E env --modify NINJA=set:${NINJA_EXECUTABLE})

    if(NOT CMAKE_CROSSCOMPILING)
      # Without a cross file meson uses the host pkg-config, so make sure it
      # also sees dependencies installed by the build.
      list(APPEND _meson_env --modify PKG_CONFIG_PATH=string_prepend:${DEPENDS_PATH}/lib/pkgconfig:)
    endif()

    # libplacebo vendors required sources as git submodules, which release
    # tarballs do not include, so fetch the repository before building.
    set(${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_SOURCE_DIR ${CMAKE_BINARY_DIR}/${CORE_BUILD_DIR}/libplacebo/src/libplacebo)

    # ExternalProject requires a source directory to exist when no download
    # method is given, so seed it before the fetch populates it.
    if(NOT EXISTS ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_SOURCE_DIR}/.git)
      file(MAKE_DIRECTORY ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_SOURCE_DIR})
      file(TOUCH ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_SOURCE_DIR}/.kodi-fetch-placeholder)
    endif()

    include(ExternalProject)
    externalproject_add(fetch-${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}
                        GIT_REPOSITORY ${LIBPLACEBO_GIT_REPOSITORY}
                        GIT_TAG ${LIBPLACEBO_GIT_TAG}
                        GIT_SUBMODULES_RECURSE TRUE
                        PREFIX ${CMAKE_BINARY_DIR}/${CORE_BUILD_DIR}/fetch-${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}
                        SOURCE_DIR ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_SOURCE_DIR}
                        CONFIGURE_COMMAND ""
                        BUILD_COMMAND ""
                        INSTALL_COMMAND "")

    set_target_properties(fetch-${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC} PROPERTIES FOLDER "External Projects")

    set(CONFIGURE_COMMAND ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_dev_env}
                          ${_meson_env}
                          ${MESON_EXECUTABLE} setup ./build
                          --buildtype=release
                          --default-library=${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_libType}
                          --prefix=${DEPENDS_PATH}
                          --libdir=lib
                          -Dlibdovi=auto
                          -Ddemos=false
                          -Dtests=false
                          ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_EXTRA_ARGS}
                          ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC}_CROSS_FILE})

    set(BUILD_COMMAND ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_dev_env}
                      ${NINJA_EXECUTABLE} -C ./build)
    set(INSTALL_COMMAND ${NINJA_EXECUTABLE} -C ./build install)
    set(BUILD_IN_SOURCE 1)

    BUILD_DEP_TARGET()

    add_dependencies(${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_BUILD_NAME} fetch-${${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC})

    # The source is a git checkout that can move on every build, so refresh the
    # ninja build after the normal steps to pick up fetched changes.
    ExternalProject_Add_Step(${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_BUILD_NAME} refresh
                             COMMAND ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_dev_env} ${NINJA_EXECUTABLE} -C ./build install
                             DEPENDEES install
                             ALWAYS TRUE
                             WORKING_DIRECTORY <SOURCE_DIR>
                             COMMENT "Refreshing libplacebo build")

    # Link libraries for the static build. These mirror what meson enables
    # from libplacebo's pkg-config dependencies.
    set(${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES)

    if(TARGET ${APP_NAME_LC}::LCMS2)
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES ${APP_NAME_LC}::LCMS2)
    endif()

    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
      foreach(_module lcms2 dovi libunwind shaderc vulkan)
        if(_module STREQUAL "lcms2" AND TARGET ${APP_NAME_LC}::LCMS2)
          continue()
        endif()

        string(TOUPPER ${_module} _module_upper)
        pkg_check_modules(PC_LIBPLACEBO_${_module_upper} QUIET IMPORTED_TARGET ${_module})
        if(TARGET PkgConfig::PC_LIBPLACEBO_${_module_upper})
          list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES PkgConfig::PC_LIBPLACEBO_${_module_upper})
        endif()
      endforeach()
      unset(_module)
      unset(_module_upper)

      if(WIN32 OR WINDOWS_STORE)
        pkg_check_modules(PC_LIBPLACEBO_SPIRV_CROSS QUIET IMPORTED_TARGET spirv-cross-c-shared)
        if(TARGET PkgConfig::PC_LIBPLACEBO_SPIRV_CROSS)
          list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES PkgConfig::PC_LIBPLACEBO_SPIRV_CROSS)
        endif()
      endif()
    endif()

    if(WIN32 OR WINDOWS_STORE)
      # d3d11 backend dependencies
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES d3d11 dxgi dxguid version)
    endif()

    if(TARGET Threads::Threads)
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES Threads::Threads)
    endif()

    list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES ${CMAKE_DL_LIBS})

    if(NOT WIN32)
      list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_LINK_LIBRARIES m)
    endif()
  endmacro()

  set(${CMAKE_FIND_PACKAGE_NAME}_MODULE_LC libplacebo)
  set(libplacebo_DISABLE_VERSION ON)

  SETUP_BUILD_VARS()

  if(WIN32 OR WINDOWS_STORE)
    set(LIBPLACEBO_BYPRODUCT placebo.lib)
  else()
    set(LIBPLACEBO_BYPRODUCT libplacebo.a)
  endif()

  message(STATUS "Building libplacebo: \(branch \"${LIBPLACEBO_GIT_TAG}\"\)")

  cmake_language(EVAL CODE "
    buildmacro${CMAKE_FIND_PACKAGE_NAME}()
  ")

  if(${${CMAKE_FIND_PACKAGE_NAME}_SEARCH_NAME}_FOUND)
    SETUP_BUILD_TARGET()

    add_dependencies(${APP_NAME_LC}::${CMAKE_FIND_PACKAGE_NAME} ${${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_BUILD_NAME})

    # We are building as a requirement, so set LIB_BUILD property to allow calling
    # modules to know we will be building, and they will want to rebuild as well.
    # Property must be set on actual TARGET and not the ALIAS
    set_target_properties(${APP_NAME_LC}::${CMAKE_FIND_PACKAGE_NAME} PROPERTIES LIB_BUILD ON)

    add_library(LIBRARY::${CMAKE_FIND_PACKAGE_NAME} ALIAS ${APP_NAME_LC}::${CMAKE_FIND_PACKAGE_NAME})

    list(APPEND ${${CMAKE_FIND_PACKAGE_NAME}_MODULE}_COMPILE_DEFINITIONS HAS_PLACEBO PL_STATIC)

    ADD_TARGET_COMPILE_DEFINITION()

    ADD_MULTICONFIG_BUILDMACRO()
  else()
    if(Libplacebo_FIND_REQUIRED)
      message(FATAL_ERROR "Libplacebo libraries were not found.")
    endif()
  endif()
endif()

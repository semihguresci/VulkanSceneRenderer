find_package(Threads REQUIRED)

add_library(VulkanSceneRenderer_video VideoDecoder.cpp VideoEncoder.cpp VideoPlayback.cpp)
target_compile_features(VulkanSceneRenderer_video PUBLIC cxx_std_23)
target_include_directories(VulkanSceneRenderer_video PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(VulkanSceneRenderer_video PRIVATE Threads::Threads)
if(WIN32)
    target_compile_definitions(VulkanSceneRenderer_video PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(ENABLE_VIDEO_DECODER OR ENABLE_VIDEO_ENCODER)
    if(WIN32)
        if(NOT IS_DIRECTORY "${CONTAINER_FFMPEG_ROOT}")
            message(FATAL_ERROR "FFmpeg video support requires CONTAINER_FFMPEG_ROOT to point to a shared FFmpeg SDK")
        endif()
        set(video_modules avformat avcodec avutil swscale)
        # A shared avcodec may load swresample even for a video-only application.
        if(EXISTS "${CONTAINER_FFMPEG_ROOT}/include/libswresample/version_major.h" OR
           EXISTS "${CONTAINER_FFMPEG_ROOT}/include/libswresample/version.h")
            list(APPEND video_modules swresample)
        endif()
        foreach(module IN LISTS video_modules)
            string(TOUPPER "${module}" module_upper)
            set(version_header "${CONTAINER_FFMPEG_ROOT}/include/lib${module}/version_major.h")
            if(NOT EXISTS "${version_header}")
                set(version_header "${CONTAINER_FFMPEG_ROOT}/include/lib${module}/version.h")
            endif()
            file(STRINGS "${version_header}" major_definition
                REGEX "^#define[ \t]+LIB${module_upper}_VERSION_MAJOR[ \t]+[0-9]+")
            string(REGEX REPLACE ".*_VERSION_MAJOR[ \t]+([0-9]+).*" "\\1" major "${major_definition}")
            if(NOT major MATCHES "^[0-9]+$")
                message(FATAL_ERROR "Could not read the FFmpeg ${module} version from ${version_header}")
            endif()
            find_library(implib NAMES "${module}" HINTS "${CONTAINER_FFMPEG_ROOT}/lib"
                NO_DEFAULT_PATH NO_CACHE REQUIRED)
            find_file(runtime NAMES "${module}-${major}.dll" HINTS "${CONTAINER_FFMPEG_ROOT}/bin"
                NO_DEFAULT_PATH NO_CACHE REQUIRED)
            add_library(ContainerVideo::${module} SHARED IMPORTED GLOBAL)
            set_target_properties(ContainerVideo::${module} PROPERTIES
                IMPORTED_IMPLIB "${implib}"
                IMPORTED_LOCATION "${runtime}"
                INTERFACE_INCLUDE_DIRECTORIES "${CONTAINER_FFMPEG_ROOT}/include")
            target_link_libraries(VulkanSceneRenderer_video PRIVATE ContainerVideo::${module})
            unset(implib)
            unset(runtime)
        endforeach()
    else()
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(ContainerFfmpeg REQUIRED IMPORTED_TARGET
            libavformat>=59 libavcodec>=59 libavutil>=57 libswscale>=6)
        target_link_libraries(VulkanSceneRenderer_video PRIVATE PkgConfig::ContainerFfmpeg)
    endif()
endif()
if(ENABLE_VIDEO_DECODER)
    target_compile_definitions(VulkanSceneRenderer_video PRIVATE CONTAINER_HAS_FFMPEG=1)
endif()
if(ENABLE_VIDEO_ENCODER)
    target_compile_definitions(VulkanSceneRenderer_video PRIVATE CONTAINER_HAS_FFMPEG_ENCODER=1)
endif()

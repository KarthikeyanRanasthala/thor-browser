ladybird_test_suite(Compositor)

if (ENABLE_SKIA)
    set(TEST_SOURCES
        TestAnimatedImage.cpp
        TestBitmapExport.cpp
        TestCanvas2DDrawImage.cpp
        TestCanvasSurfaceRegistry.cpp
        TestOpenGLContext.cpp
        TestVideoFrameHolds.cpp
        TestVSyncScheduler.cpp
    )

    # These drive Skia directly, and the compositor keeps its Skia dependency private.
    list(APPEND TEST_SOURCES
        TestForceDarkImageFilter.cpp
        TestPaintingSurface.cpp
        TestYUVData.cpp
    )

    if (APPLE)
        list(APPEND TEST_SOURCES TestVideoSurfaceImage.mm)
        target_link_libraries(TestCompositor PRIVATE "-framework CoreVideo")
    endif()

    target_link_libraries(TestCompositor PRIVATE ${ANGLE_TARGETS} skia)
else()
    set(TEST_SOURCES TestAnimatedImage.cpp TestCanvasSurfaceRegistry.cpp TestVideoFrameHolds.cpp TestVSyncScheduler.cpp)
endif()
if (ENABLE_THORVG_RASTERIZER)
    ladybird_test("" "Compositor" NAME "TestThorVGPainter")
    target_sources(TestThorVGPainter PRIVATE TestDisplayListPlayerThorVG.cpp)
    target_link_libraries(TestThorVGPainter PRIVATE compositorservice LibCompositing LibGfx harfbuzz)
endif()
if (ENABLE_THORVG_GL)
    ladybird_test(TestThorVGGL.cpp "Compositor" LIBS compositorservice LibCompositing LibGfx)
    # Hosted macOS runners can lack an accelerated pixel format. Once one is available,
    # context creation, drawing and framebuffer assertions must all succeed.
    set_tests_properties(TestThorVGGL PROPERTIES LABELS "gpu"
        SKIP_REGULAR_EXPRESSION "ThorVG GL could not find an accelerated OpenGL pixel format")
endif()

# Draws what a hardware decoder decodes onto surfaces.
if (ENABLE_SKIA AND LINUX AND USE_VULKAN_DMABUF_IMAGES)
    list(APPEND TEST_SOURCES TestVulkanVideoFrameAlpha.cpp)
endif()

target_sources(TestCompositor PRIVATE ${TEST_SOURCES})
target_link_libraries(TestCompositor PRIVATE compositorservice LibCompositing LibGfx)
if ("TestVulkanVideoFrameAlpha.cpp" IN_LIST TEST_SOURCES)
    target_link_libraries(TestCompositor PRIVATE LibMedia LibMediaCodecs LibPlatformFeatures Vulkan::Vulkan libmedia_test_demuxer)
endif()

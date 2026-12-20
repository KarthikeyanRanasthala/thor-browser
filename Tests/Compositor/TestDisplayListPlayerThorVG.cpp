/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/DisplayListPlayerThorVG.h>
#include <Compositor/PaintingSurface.h>
#include <LibCore/MappedFile.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Font/Font.h>
#include <LibMediaCodecs/VideoFramePool.h>
#include <LibTest/TestCase.h>
#include <harfbuzz/hb.h>
#include <sys/mman.h>

static u32 glyph_id_for(Gfx::Font const& font, u32 code_point)
{
    hb_codepoint_t glyph_id = 0;
    if (!hb_font_get_nominal_glyph(font.harfbuzz_font(), code_point, &glyph_id))
        return 0;
    return glyph_id;
}

static void fill_rect(Compositing::RustFFI::FfiRasterPainter const& painter, Gfx::FloatRect rect, Gfx::Color color)
{
    Compositing::RustFFI::FfiShape shape {};
    shape.kind = Compositing::RustFFI::ShapeKind::Rect;
    shape.rect = rect;
    Compositing::RustFFI::FfiPaint paint {};
    paint.source_kind = Compositing::RustFFI::PaintSourceKind::Color;
    paint.color = color;
    paint.opacity = 1.f;
    paint.compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal;
    painter.fill(painter.context, &shape, &paint);
}

TEST_CASE(thorvg_draws_into_existing_pixels_and_restores_nested_clips)
{
    auto bitmap = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 48, 32 }));
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    Compositor::DisplayListPlayerThorVG::clear(*surface, Gfx::Color::White);
    surface->clip_rect({ 3, 2, 42, 29 });
    surface->translate(4, 0);
    Compositor::DrawnFonts fonts;
    Compositor::DisplayListPlayerThorVG player;
    auto painter = player.begin(*surface, fonts, nullptr);
    Compositing::ReplayClip clip { { 1, 1, 9, 10 }, {}, Compositing::ClipMode::Intersect, true };
    painter.push_clip(painter.context, &clip);
    fill_rect(painter, { 0, 0, 48, 32 }, Gfx::Color::Red);
    painter.pop(painter.context);
    fill_rect(painter, { 25, 6, 3, 3 }, Gfx::Color::Blue);
    player.end();
    EXPECT_EQ(bitmap->get_pixel(7, 4), Gfx::Color(Gfx::Color::Red));
    EXPECT_EQ(bitmap->get_pixel(30, 7), Gfx::Color(Gfx::Color::Blue));
    EXPECT_EQ(bitmap->get_pixel(3, 4), Gfx::Color(Gfx::Color::White));
    EXPECT_EQ(bitmap->get_pixel(7, 1), Gfx::Color(Gfx::Color::White));
    EXPECT_EQ(bitmap->get_pixel(20, 8), Gfx::Color(Gfx::Color::White));
}

TEST_CASE(thorvg_masks_content_without_painting_the_mask_onto_the_page)
{
    auto bitmap = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 32, 16 }));
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    Compositor::DisplayListPlayerThorVG::clear(*surface, Gfx::Color::White);
    Compositor::DrawnFonts fonts;
    Compositor::DisplayListPlayerThorVG player;
    auto painter = player.begin(*surface, fonts, nullptr);

    auto push_plain_layer = [&] {
        Compositing::ReplayLayer layer {};
        layer.opacity = 1.f;
        layer.blend_mode = Gfx::CompositingAndBlendingOperator::Normal;
        layer.is_masked = true;
        painter.push_layer(painter.context, &layer);
    };
    auto push_mask_layer = [&](Compositing::LayerColorFilter filter) {
        Compositing::ReplayLayer layer {};
        layer.opacity = 1.f;
        layer.blend_mode = Gfx::CompositingAndBlendingOperator::DestinationIn;
        layer.color_filter = filter;
        painter.push_layer(painter.context, &layer);
    };

    Compositing::ReplayClip alpha_clip { { 4, 0, 24, 16 }, {}, Compositing::ClipMode::Intersect, true };
    painter.push_clip(painter.context, &alpha_clip);
    push_plain_layer();
    fill_rect(painter, { 0, 0, 32, 16 }, Gfx::Color::Blue);
    push_mask_layer(Compositing::LayerColorFilter::None);
    fill_rect(painter, { 0, 0, 10, 16 }, Gfx::Color::Black);
    fill_rect(painter, { 10, 0, 10, 16 }, Gfx::Color(0, 0, 0, 128));
    painter.pop(painter.context);
    painter.pop(painter.context);
    painter.pop(painter.context);

    Compositing::ReplayClip luma_clip { { 0, 8, 32, 8 }, {}, Compositing::ClipMode::Intersect, true };
    painter.push_clip(painter.context, &luma_clip);
    push_plain_layer();
    fill_rect(painter, { 0, 8, 32, 8 }, Gfx::Color::Red);
    push_mask_layer(Compositing::LayerColorFilter::LuminanceToAlpha);
    fill_rect(painter, { 0, 8, 16, 8 }, Gfx::Color::Black);
    fill_rect(painter, { 16, 8, 16, 8 }, Gfx::Color::White);
    painter.pop(painter.context);
    painter.pop(painter.context);
    painter.pop(painter.context);

    painter.push_clip(painter.context, &alpha_clip);
    push_plain_layer();
    fill_rect(painter, { 4, 0, 24, 16 }, Gfx::Color::Black);
    push_mask_layer(Compositing::LayerColorFilter::None);
    painter.pop(painter.context);
    painter.pop(painter.context);
    painter.pop(painter.context);

    fill_rect(painter, { 29, 0, 3, 3 }, Gfx::Color::Green);
    player.end();

    EXPECT_EQ(bitmap->get_pixel(2, 2), Gfx::Color(Gfx::Color::White));
    EXPECT_EQ(bitmap->get_pixel(6, 2), Gfx::Color(Gfx::Color::Blue));
    auto faded = bitmap->get_pixel(12, 2);
    EXPECT(faded.red() >= 126 && faded.red() <= 129);
    EXPECT_EQ(faded.red(), faded.green());
    EXPECT_EQ(faded.blue(), 255);
    EXPECT_EQ(bitmap->get_pixel(22, 2), Gfx::Color(Gfx::Color::White));
    EXPECT_EQ(bitmap->get_pixel(6, 12), Gfx::Color(Gfx::Color::Blue));
    auto red = bitmap->get_pixel(22, 12);
    EXPECT_EQ(red.red(), 255);
    EXPECT(red.green() <= 1 && red.blue() <= 1);
    EXPECT_EQ(bitmap->get_pixel(30, 1), Gfx::Color(Gfx::Color::Green));
}

TEST_CASE(thorvg_draws_both_positioned_glyphs_from_a_registered_font)
{
    auto file = MUST(Core::MappedFile::map("../LibGfx/test-inputs/fonts/text.ttf"sv));
    auto typeface = MUST(Gfx::Typeface::try_load_from_mapped_file(move(file), 0));
    auto font = typeface->font(16);
    auto bitmap = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 80, 40 }));
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
    Compositor::DisplayListPlayerThorVG::clear(*surface, Gfx::Color::White);
    Compositor::DrawnFonts fonts;
    Compositing::DisplayListGlyph glyphs[] = {
        { { 0, 0 }, glyph_id_for(*font, 'A') },
        { { 40, 0 }, glyph_id_for(*font, 'A') }
    };
    EXPECT_NE(glyphs[0].glyph_id, 0u);
    Compositing::RustFFI::GlyphRunDraw run {};
    run.font_id = fonts.add(font);
    run.glyphs = glyphs;
    run.baseline_start = { 4, 2 };
    run.scale = 1.f;
    run.horizontal_scale = 1.f;
    Compositing::RustFFI::FfiPaint paint {};
    paint.source_kind = Compositing::RustFFI::PaintSourceKind::Color;
    paint.color = Gfx::Color::Black;
    paint.opacity = 1.f;
    paint.compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal;
    Compositor::DisplayListPlayerThorVG player;
    auto painter = player.begin(*surface, fonts, nullptr);
    painter.draw_glyph_run(painter.context, &run, &paint);
    player.end();
    size_t ink = 0;
    for (int y = 0; y < bitmap->height(); ++y) {
        for (int x = 0; x < 40; ++x) {
            auto pixel = bitmap->get_pixel(x, y);
            EXPECT_EQ(pixel, bitmap->get_pixel(x + 40, y));
            if (pixel.red() < 200)
                ++ink;
        }
    }
    EXPECT(ink > 10);
}

TEST_CASE(thorvg_composites_a_cropped_tile_into_a_shared_page)
{
    auto tile = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 12, 12 }));
    auto page = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 32, 24 }));
    auto source = Gfx::PaintingSurface::wrap_bitmap(*tile);
    auto target = Gfx::PaintingSurface::wrap_bitmap(*page);
    Compositor::DisplayListPlayerThorVG::clear(*target, Gfx::Color::White);
    Compositor::DisplayListPlayerThorVG::clear(*source, Gfx::Color::Transparent);
    tile->set_pixel(5, 6, Gfx::Color::Red);
    Compositor::DisplayListPlayerThorVG::blit(*target, *source, { 3, 4, 6, 6 }, { 10, 8, 6, 6 }, true);
    EXPECT_EQ(page->get_pixel(12, 10), Gfx::Color(Gfx::Color::Red));
    EXPECT_EQ(page->get_pixel(10, 8), Gfx::Color(Gfx::Color::Transparent));
    EXPECT_EQ(page->get_pixel(9, 8), Gfx::Color(Gfx::Color::White));
}

TEST_CASE(thorvg_replays_successive_video_frames_from_the_same_sink)
{
    auto layout = MUST(Media::frame_plane_layout({ 4, 4 }, 8, Media::Subsampling::yuv420()));
    auto page = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 16, 16 }));
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*page);
    Compositor::DrawnFonts fonts;
    Compositor::DisplayListPlayerThorVG player;
    Media::VideoSinkHandle sink { 7 };
    Optional<Compositor::RetainedVideoFrame> current_frame;
    auto paint = [&] {
        Compositor::DisplayListPlayerThorVG::clear(*surface, Gfx::Color::Red);
        auto painter = player.begin(*surface, fonts, nullptr, [&](Media::VideoSinkHandle handle) {
            EXPECT_EQ(handle, sink);
            return current_frame;
        });
        Compositing::RustFFI::FfiImageSource source {};
        source.kind = Compositing::RustFFI::ImageSourceKind::VideoSink;
        source.video_sink_handle = sink;
        Compositing::RustFFI::ImageDraw draw {};
        draw.dst_rect = { 3, 4, 8, 8 };
        draw.scaling_mode = Gfx::ScalingMode::NearestNeighbor;
        draw.opacity = 1.f;
        draw.compositing_and_blending_operator = Gfx::CompositingAndBlendingOperator::Normal;
        struct DrawContext {
            Compositing::RustFFI::FfiRasterPainter const* painter;
            Compositing::RustFFI::ImageDraw const* draw;
        } ctx { &painter, &draw };
        painter.with_image(
            painter.context, &source,
            [](void* raw_ctx, void const* image) {
                auto const& c = *static_cast<DrawContext const*>(raw_ctx);
                c.painter->draw_image(c.painter->context, image, c.draw);
            },
            &ctx);
        player.end();
        EXPECT_EQ(page->get_pixel(2, 6), Gfx::Color(Gfx::Color::Red));
        return page->get_pixel(6, 6);
    };
    auto present = [&](u8 luma) {
        auto frame = Compositor::RetainedVideoFrame::adopt(ladybird_media_rust_video_frame_create_in_new_buffer(4, 4, 8, true, true, 1)).release_value();
        auto size = static_cast<size_t>(frame.view().pixels.shared_memory_size);
        VERIFY(size >= layout.total_byte_count);
        auto* mapped = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<int>(frame.view().pixels.shared_memory), 0);
        VERIFY(mapped != MAP_FAILED);
        memset(mapped, 128, layout.total_byte_count);
        memset(mapped, luma, layout.y_size);
        munmap(mapped, size);
        current_frame = move(frame);
        return paint();
    };
    auto dark = present(16);
    EXPECT(dark.red() < 32 && dark.green() < 32 && dark.blue() < 32);
    EXPECT_EQ(paint(), dark);
    current_frame = {};
    auto light = present(235);
    EXPECT(light.red() > 220 && light.green() > 220 && light.blue() > 220);
    current_frame = {};
    EXPECT_EQ(paint(), Gfx::Color(Gfx::Color::Red));
}

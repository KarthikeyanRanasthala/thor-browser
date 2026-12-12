/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/DisplayListPlayerThorVG.h>
#include <Compositor/PaintingSurface.h>
#include <LibCompositing/DisplayList/DisplayListCommand.h>
#include <LibCore/File.h>
#include <LibCore/MappedFile.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Font/Font.h>
#include <LibMediaCodecs/VideoFramePool.h>
#include <LibMediaCodecs/VideoSurface.h>
#include <LibTest/TemporaryDirectory.h>
#include <LibTest/TestCase.h>
#include <harfbuzz/hb.h>

static u32 glyph_id_for(Gfx::Font const& font, u32 code_point)
{
    hb_codepoint_t glyph_id = 0;
    if (!hb_font_get_nominal_glyph(font.harfbuzz_font(), code_point, &glyph_id))
        return 0;
    return glyph_id;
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
    auto fill = [&](Gfx::IntRect rect, Gfx::Color color) {
        Compositing::RustFFI::ResolvedFillRect command { rect, color, Gfx::CompositingAndBlendingOperator::Normal };
        painter.fill_rect(painter.context, &command);
    };
    Compositing::ReplayClip clip { { 1, 1, 9, 10 }, {}, Compositing::ClipMode::Intersect };
    painter.push_clip(painter.context, &clip);
    fill({ 0, 0, 48, 32 }, Gfx::Color::Red);
    painter.pop(painter.context);
    fill({ 25, 6, 3, 3 }, Gfx::Color::Blue);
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
    auto fill = [&](Gfx::IntRect rect, Gfx::Color color) {
        Compositing::RustFFI::ResolvedFillRect command { rect, color, Gfx::CompositingAndBlendingOperator::Normal };
        painter.fill_rect(painter.context, &command);
    };
    Compositing::ReplayMask mask { { 4, 0, 24, 16 }, Gfx::MaskKind::Alpha };
    painter.push_mask(painter.context, &mask, nullptr);
    fill({ 0, 0, 32, 16 }, Gfx::Color::Blue);
    painter.begin_mask_content(painter.context, &mask);
    fill({ 0, 0, 10, 16 }, Gfx::Color::Black);
    fill({ 10, 0, 10, 16 }, Gfx::Color(0, 0, 0, 128));
    painter.pop_mask(painter.context);

    Compositing::RustFFI::IsolatedGroup group { { 0, 8, 32, 8 }, 1, Gfx::CompositingAndBlendingOperator::Normal, nullptr, 0 };
    painter.begin_isolated_group(painter.context, &group);
    fill({ 0, 8, 32, 8 }, Gfx::Color::Red);
    painter.begin_isolated_group_mask(painter.context, Gfx::MaskKind::Luminance);
    fill({ 0, 8, 16, 8 }, Gfx::Color::Black);
    fill({ 16, 8, 16, 8 }, Gfx::Color::White);
    painter.end_isolated_group_mask(painter.context);
    painter.end_isolated_group(painter.context);
    painter.push_mask(painter.context, &mask, nullptr);
    fill({ 4, 0, 24, 16 }, Gfx::Color::Black);
    painter.begin_mask_content(painter.context, &mask);
    painter.pop_mask(painter.context);
    fill({ 29, 0, 3, 3 }, Gfx::Color::Green);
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
    Compositing::DrawGlyphRun run {};
    run.font_id = fonts.add(font);
    run.glyphs = { 0, sizeof(glyphs) };
    run.translation = { 4, 2 };
    run.color = Gfx::Color::Black;
    run.scale = 1;
    Compositor::DisplayListPlayerThorVG player;
    auto painter = player.begin(*surface, fonts, nullptr);
    painter.play_command(painter.context, run.command_type, reinterpret_cast<u8 const*>(&run), reinterpret_cast<u8 const*>(glyphs), sizeof(glyphs));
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
    Media::VideoFrameMetadata metadata {
        .timestamp = {},
        .duration = AK::Duration::from_milliseconds(33),
        .size = { 4, 4 },
        .bit_depth = 8,
        .subsampling = Media::Subsampling::yuv420(),
        .color_metadata = {},
        .alpha_type = {},
        .attached_alpha_bit_depth = {},
    };
    auto layout = MUST(Media::frame_plane_layout(metadata.size, metadata.bit_depth, metadata.subsampling));
    Test::TemporaryDirectory directory { "ThorVGVideoFrame"sv };
    auto file = MUST(Core::File::open(directory.path().append("planes"sv).string(), Core::File::OpenMode::ReadWrite));
    MUST(file->truncate(layout.total_byte_count));
    auto buffer = MUST(Core::AnonymousBuffer::create_from_anon_fd(file->leak_fd(), layout.total_byte_count));
    memset(buffer.data<u8>(), 128, layout.total_byte_count);

    auto page = MUST(Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, { 16, 16 }));
    auto surface = Gfx::PaintingSurface::wrap_bitmap(*page);
    Compositor::DrawnFonts fonts;
    Compositor::DisplayListPlayerThorVG player;
    Media::VideoSinkHandle sink { 7 };
    Compositing::DrawVideoFrame command { { 3, 4, 8, 8 }, sink, Gfx::ScalingMode::NearestNeighbor };
    RefPtr<Media::VideoFrame> current_frame;
    auto paint = [&] {
        Compositor::DisplayListPlayerThorVG::clear(*surface, Gfx::Color::Red);
        auto painter = player.begin(*surface, fonts, nullptr, [&](Media::VideoSinkHandle handle) {
            EXPECT_EQ(handle, sink);
            return current_frame;
        });
        painter.play_command(painter.context, command.command_type, reinterpret_cast<u8 const*>(&command), nullptr, 0);
        player.end();
        EXPECT_EQ(page->get_pixel(2, 6), Gfx::Color(Gfx::Color::Red));
        return page->get_pixel(6, 6);
    };
    auto present = [&](u8 luma) {
        memset(buffer.data<u8>(), luma, layout.y_size);
        current_frame = MUST(Media::create_received_video_frame(metadata, buffer, {}, 1, [] { }));
        return paint();
    };
    auto dark = present(16);
    EXPECT(dark.red() < 32 && dark.green() < 32 && dark.blue() < 32);
    EXPECT_EQ(paint(), dark);
    current_frame = nullptr;
    auto light = present(235);
    EXPECT(light.red() > 220 && light.green() > 220 && light.blue() > 220);
    current_frame = nullptr;
    EXPECT_EQ(paint(), Gfx::Color(Gfx::Color::Red));
}

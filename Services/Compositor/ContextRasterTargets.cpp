/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Utf8View.h>
#include <Compositor/ContextRasterTargets.h>
#include <LibGfx/Font/Font.h>
#include <LibGfx/Font/FontDatabase.h>

#ifdef LADYBIRD_WITHOUT_SKIA
#    include <harfbuzz/hb.h>
#else
#    include <Compositor/FontSkia.h>
#    include <core/SkFont.h>
#    include <core/SkFontMetrics.h>
#    include <core/SkFontTypes.h>
#endif

namespace Compositor {

ContextRasterTargets::ContextRasterTargets(OwnedCanvasSurfaces canvas_surfaces)
    : m_canvas_surfaces(canvas_surfaces)
{
}

bool ContextRasterTargets::describe_display_list_fonts(ReadonlySpan<Compositing::DisplayListFontDescription> descriptions, Compositing::RegisteredTypefaces const& registered_typefaces)
{
    if (!m_fonts.add_described_fonts_made_of_registered_typefaces(descriptions, registered_typefaces))
        return false;
    for (auto const& description : descriptions)
        m_described_font_ids.set(description.id.value());
    return true;
}

void ContextRasterTargets::retain_only_fonts(ReadonlySpan<u64> font_ids, bool keep_described_fonts)
{
    if (!keep_described_fonts)
        m_described_font_ids.clear();
    if (m_described_font_ids.is_empty()) {
#ifdef LADYBIRD_WITHOUT_SKIA
        (void)m_fonts.retain_only(font_ids);
#else
        m_raster_cache.forget_fonts(m_fonts.retain_only(font_ids));
#endif
        return;
    }

    // A stack preparation completion can present a frame between a font description and the list that uses it.
    Vector<u64> retained_ids { font_ids };
    for (auto id : m_described_font_ids)
        retained_ids.append(id);
#ifdef LADYBIRD_WITHOUT_SKIA
    (void)m_fonts.retain_only(retained_ids.span());
#else
    m_raster_cache.forget_fonts(m_fonts.retain_only(retained_ids.span()));
#endif
}

void ContextRasterTargets::retain_only_image_frames(ReadonlySpan<u64> image_frame_ids)
{
#ifdef LADYBIRD_WITHOUT_SKIA
    (void)m_image_frames.retain_only(image_frame_ids);
#else
    m_raster_cache.forget_image_frames(m_image_frames.retain_only(image_frame_ids));
#endif
}

static RefPtr<Gfx::Font> fallback_font_of_overlay_labels(float font_size_in_points)
{
    static Optional<Utf16FlyString> s_system_sans_serif_family;
    auto& font_database = Gfx::FontDatabase::the();
    if (!s_system_sans_serif_family.has_value())
        s_system_sans_serif_family = font_database.resolve_family("sans-serif"sv, 400, 0);
    if (s_system_sans_serif_family.has_value()) {
        if (auto font = font_database.get(*s_system_sans_serif_family, font_size_in_points, 400, Gfx::FontWidth::Normal, 0))
            return font;
    }
    return font_database.get("SerenitySans"_utf16_fly_string, font_size_in_points, 400, Gfx::FontWidth::Normal, 0);
}

void ContextRasterTargets::shape_overlay_label(Optional<StringView> font_family, float font_size_in_points, double device_pixel_ratio, StringView text, void* receiver, void (*receive)(void*, RustFFI::FfiOverlayLabel const*))
{
    RefPtr<Gfx::Font> font;
    if (font_family.has_value())
        font = Gfx::FontDatabase::the().get(Utf16FlyString::from_utf8(*font_family), font_size_in_points, 400, Gfx::FontWidth::Normal, 0);
    if (!font)
        font = fallback_font_of_overlay_labels(font_size_in_points);
    if (!font)
        return;
#ifdef LADYBIRD_WITHOUT_SKIA
    Vector<u32> glyph_ids;
    Vector<float> glyph_x_positions;
    float width = 0;
    for (auto code_point : Utf8View(text)) {
        hb_codepoint_t glyph_id = 0;
        if (!hb_font_get_nominal_glyph(font->harfbuzz_font(), code_point, &glyph_id))
            glyph_id = 0;
        glyph_ids.append(glyph_id);
        glyph_x_positions.append(width);
        width += font->horizontal_advance_of_code_point(code_point).value_or(0) * device_pixel_ratio;
    }
    RustFFI::FfiOverlayLabel label {
        .font_id = m_overlay_fonts.add(*font).value(),
        .glyph_ids = glyph_ids.span(),
        .glyph_x_positions = glyph_x_positions.span(),
        .width = width,
        .ascent = static_cast<float>(-font->pixel_metrics().ascent * device_pixel_ratio),
        .descent = static_cast<float>(font->pixel_metrics().descent * device_pixel_ratio),
        .font_ascent = font->pixel_metrics().ascent,
    };
    receive(receiver, &label);
#else
    auto skia_font = Compositor::skia_font(*font, static_cast<float>(device_pixel_ratio));
    if (!skia_font.has_value())
        return;

    auto glyph_count = skia_font->countText(text.characters_without_null_termination(), text.length(), SkTextEncoding::kUTF8);
    Vector<SkGlyphID> glyphs;
    glyphs.resize(glyph_count);
    skia_font->textToGlyphs(text.characters_without_null_termination(), text.length(), SkTextEncoding::kUTF8, { glyphs.data(), glyphs.size() });
    Vector<float> glyph_x_positions;
    glyph_x_positions.resize(glyph_count);
    skia_font->getXPos({ glyphs.data(), glyphs.size() }, { glyph_x_positions.data(), glyph_x_positions.size() });
    Vector<u32> glyph_ids;
    glyph_ids.ensure_capacity(glyph_count);
    for (auto glyph : glyphs)
        glyph_ids.unchecked_append(glyph);
    SkFontMetrics font_metrics;
    skia_font->getMetrics(&font_metrics);
    RustFFI::FfiOverlayLabel label {
        .font_id = m_overlay_fonts.add(*font).value(),
        .glyph_ids = glyph_ids.span(),
        .glyph_x_positions = glyph_x_positions.span(),
        .width = skia_font->measureText(text.characters_without_null_termination(), text.length(), SkTextEncoding::kUTF8),
        .ascent = font_metrics.fAscent,
        .descent = font_metrics.fDescent,
        .font_ascent = font->pixel_metrics().ascent,
    };
    receive(receiver, &label);
#endif
}

bool ContextRasterTargets::set_drawn_video_sinks(ReadonlySpan<u64> scene_handles, ReadonlySpan<u64> previous_handles)
{
    m_scene_video_sinks.clear();
    for (auto handle : scene_handles)
        m_scene_video_sinks.set(Media::VideoSinkHandle { handle });
    auto drawn_video_sinks = m_scene_video_sinks;
    for (auto handle : previous_handles)
        drawn_video_sinks.set(Media::VideoSinkHandle { handle });
    bool changed = drawn_video_sinks.size() != m_drawn_video_sinks.size();
    for (auto handle : m_drawn_video_sinks) {
        if (drawn_video_sinks.contains(handle))
            continue;
#ifndef LADYBIRD_WITHOUT_SKIA
        m_raster_cache.forget_video_sink(handle);
#endif
        changed = true;
    }
    if (!changed)
        return false;
    m_drawn_video_sinks = move(drawn_video_sinks);
    return true;
}

}

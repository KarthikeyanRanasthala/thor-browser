/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/DisplayListPlayerThorVG.h>
#include <Compositor/PaintingSurface.h>
#include <Compositor/ThorVGRaster.h>
#include <LibGfx/AffineTransform.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/CornerRadii.h>
#include <LibGfx/DecodedImageFrame.h>
#include <LibGfx/Font/Font.h>
#include <LibGfx/Matrix4x4.h>
#include <LibGfx/PathData.h>
#include <algorithm>
#include <cmath>
#ifdef ENABLE_THORVG_GL
#    include <Compositor/ThorVGGLTarget.h>
#endif

namespace Compositor {

using namespace Compositing;
namespace Replay = Compositing::RustFFI;

#ifdef LADYBIRD_WITHOUT_SKIA
void DisplayListPlayerThorVG::set_enabled(bool) { }
bool DisplayListPlayerThorVG::enabled() { return true; }
#else
static bool s_enabled;
void DisplayListPlayerThorVG::set_enabled(bool enabled) { s_enabled = enabled; }
bool DisplayListPlayerThorVG::enabled() { return s_enabled; }
#endif

static tvg::ColorSpace pixel_format(Gfx::BitmapFormat format, Gfx::AlphaType alpha)
{
    bool bgra = format == Gfx::BitmapFormat::BGRA8888 || format == Gfx::BitmapFormat::BGRx8888;
    if (alpha == Gfx::AlphaType::Unpremultiplied)
        return bgra ? tvg::ColorSpace::ARGB8888S : tvg::ColorSpace::ABGR8888S;
    return bgra ? tvg::ColorSpace::ARGB8888 : tvg::ColorSpace::ABGR8888;
}

static tvg::Matrix tvg_matrix(Gfx::FloatMatrix4x4 const& m)
{
    return { m[0, 0], m[0, 1], m[0, 3], m[1, 0], m[1, 1], m[1, 3], 0, 0, 1 };
}

static tvg::Matrix tvg_matrix(Gfx::AffineTransform const& t)
{
    return { t.a(), t.c(), t.e(), t.b(), t.d(), t.f(), 0, 0, 1 };
}

static Gfx::FloatMatrix4x4 multiply(Gfx::FloatMatrix4x4 const& a, Gfx::FloatMatrix4x4 const& b)
{
    Gfx::FloatMatrix4x4 out {};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t col = 0; col < 4; ++col) {
            float sum = 0;
            for (size_t k = 0; k < 4; ++k)
                sum += a[row, k] * b[k, col];
            out[row, col] = sum;
        }
    }
    return out;
}

#ifdef ENABLE_THORVG_GL
static bool is_identity(Gfx::FloatMatrix4x4 const& m)
{
    for (size_t row = 0; row < 4; ++row)
        for (size_t col = 0; col < 4; ++col)
            if (m[row, col] != (row == col ? 1.f : 0.f))
                return false;
    return true;
}
#endif

static Gfx::FloatMatrix4x4 affine_to_matrix(Gfx::AffineTransform const& t)
{
    auto m = Gfx::FloatMatrix4x4::identity();
    m[0, 0] = t.a();
    m[0, 1] = t.c();
    m[0, 3] = t.e();
    m[1, 0] = t.b();
    m[1, 1] = t.d();
    m[1, 3] = t.f();
    return m;
}

static Gfx::IntRect map_rect_to_int(Gfx::FloatMatrix4x4 const& m, Gfx::FloatRect r)
{
    Gfx::FloatPoint corners[4] = {
        { r.left(), r.top() },
        { r.right(), r.top() },
        { r.right(), r.bottom() },
        { r.left(), r.bottom() },
    };
    float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    for (size_t i = 0; i < 4; ++i) {
        float x = m[0, 0] * corners[i].x() + m[0, 1] * corners[i].y() + m[0, 3];
        float y = m[1, 0] * corners[i].x() + m[1, 1] * corners[i].y() + m[1, 3];
        if (i == 0) {
            min_x = max_x = x;
            min_y = max_y = y;
        } else {
            min_x = min(min_x, x);
            min_y = min(min_y, y);
            max_x = max(max_x, x);
            max_y = max(max_y, y);
        }
    }
    return Gfx::FloatRect(min_x, min_y, max_x - min_x, max_y - min_y).to_rounded<int>();
}

static Gfx::FloatMatrix4x4 translate(float x, float y)
{
    auto m = Gfx::FloatMatrix4x4::identity();
    m[0, 3] = x;
    m[1, 3] = y;
    return m;
}

static Gfx::FloatMatrix4x4 scale_by(float x, float y)
{
    auto m = Gfx::FloatMatrix4x4::identity();
    m[0, 0] = x;
    m[1, 1] = y;
    return m;
}

static Gfx::FloatMatrix4x4 map_rect(Gfx::FloatRect src, Gfx::FloatRect dst)
{
    return multiply(multiply(translate(dst.x(), dst.y()), scale_by(dst.width() / src.width(), dst.height() / src.height())), translate(-src.x(), -src.y()));
}

static bool can_transform(Gfx::FloatMatrix4x4 const& m)
{
    for (size_t row = 0; row < 4; ++row)
        for (size_t column = 0; column < 4; ++column)
            if (!isfinite(m[row, column]))
                return false;
    return m[3, 0] == 0 && m[3, 1] == 0 && m[3, 3] == 1;
}

static void append_rounded_rect_radii(tvg::Shape& shape, Gfx::FloatRect r, float tl_x, float tl_y, float tr_x, float tr_y, float br_x, float br_y, float bl_x, float bl_y)
{
    if (r.is_empty())
        return;
    if (tl_x <= 0 && tl_y <= 0 && tr_x <= 0 && tr_y <= 0 && br_x <= 0 && br_y <= 0 && bl_x <= 0 && bl_y <= 0) {
        shape.appendRect(r.x(), r.y(), r.width(), r.height(), 0, 0);
        return;
    }
    auto factor = 1.f;
    auto fit = [&](float a, float b, float extent) {
        if (a + b > extent && a + b > 0)
            factor = min(factor, extent / (a + b));
    };
    fit(tl_x, tr_x, r.width());
    fit(bl_x, br_x, r.width());
    fit(tl_y, bl_y, r.height());
    fit(tr_y, br_y, r.height());
    constexpr float k = .55228475f;
    auto corner = [&](float x, float y, float ax, float ay, float bx, float by) {
        shape.lineTo(x + ax, y + ay);
        shape.cubicTo(x + ax * (1 - k), y + ay * (1 - k), x + bx * (1 - k), y + by * (1 - k), x + bx, y + by);
    };
    shape.moveTo(r.left() + factor * tl_x, r.top());
    corner(r.right(), r.top(), -factor * tr_x, 0, 0, factor * tr_y);
    corner(r.right(), r.bottom(), 0, -factor * br_y, -factor * br_x, 0);
    corner(r.left(), r.bottom(), factor * bl_x, 0, 0, -factor * bl_y);
    corner(r.left(), r.top(), 0, factor * tl_y, factor * tl_x, 0);
    shape.close();
}

static void append_rounded_rect(tvg::Shape& shape, Gfx::FloatRect r, Gfx::CornerRadii corners)
{
    append_rounded_rect_radii(shape, r,
        corners.top_left.horizontal_radius, corners.top_left.vertical_radius,
        corners.top_right.horizontal_radius, corners.top_right.vertical_radius,
        corners.bottom_right.horizontal_radius, corners.bottom_right.vertical_radius,
        corners.bottom_left.horizontal_radius, corners.bottom_left.vertical_radius);
}

static void append_rounded_rect(tvg::Shape& shape, Replay::RoundedRect const& rr)
{
    append_rounded_rect_radii(shape, rr.rect,
        rr.corner_radii[0].width(), rr.corner_radii[0].height(),
        rr.corner_radii[1].width(), rr.corner_radii[1].height(),
        rr.corner_radii[2].width(), rr.corner_radii[2].height(),
        rr.corner_radii[3].width(), rr.corner_radii[3].height());
}

static tvg::Shape* rounded_rect(Gfx::FloatRect rect, Gfx::CornerRadii corners = {})
{
    auto* shape = tvg::Shape::gen();
    append_rounded_rect(*shape, rect, corners);
    return shape;
}

static tvg::Shape* decoded_shape(ReadonlyBytes bytes, Gfx::WindingRule rule)
{
    tvg::Shape* shape = nullptr;
    Gfx::with_contours_of_serialized_path(bytes, [&](auto const& path) { shape = thorvg_shape(path, rule); });
    return shape;
}

static tvg::BlendMethod blend_method(Gfx::CompositingAndBlendingOperator op)
{
    using Op = Gfx::CompositingAndBlendingOperator;
    using Blend = tvg::BlendMethod;
    switch (op) {
    case Op::Multiply:
        return Blend::Multiply;
    case Op::Screen:
        return Blend::Screen;
    case Op::Overlay:
        return Blend::Overlay;
    case Op::Darken:
        return Blend::Darken;
    case Op::Lighten:
        return Blend::Lighten;
    case Op::ColorDodge:
        return Blend::ColorDodge;
    case Op::ColorBurn:
        return Blend::ColorBurn;
    case Op::HardLight:
        return Blend::HardLight;
    case Op::SoftLight:
        return Blend::SoftLight;
    case Op::Difference:
        return Blend::Difference;
    case Op::Exclusion:
        return Blend::Exclusion;
    case Op::Hue:
        return Blend::Hue;
    case Op::Saturation:
        return Blend::Saturation;
    case Op::Color:
        return Blend::Color;
    case Op::Luminosity:
        return Blend::Luminosity;
    case Op::Lighter:
    case Op::PlusLighter:
        return Blend::Add;
    default:
        return Blend::Normal;
    }
}

static tvg::FillSpread spread_method(DisplayListGradientSpreadMethod spread)
{
    switch (spread) {
    case DisplayListGradientSpreadMethod::Repeat:
        return tvg::FillSpread::Repeat;
    case DisplayListGradientSpreadMethod::Reflect:
        return tvg::FillSpread::Reflect;
    default:
        return tvg::FillSpread::Pad;
    }
}

static tvg::FilterMethod filter_method(Gfx::ScalingMode mode)
{
    return mode == Gfx::ScalingMode::NearestNeighbor ? tvg::FilterMethod::Nearest : tvg::FilterMethod::Bilinear;
}

static Replay::CanvasAtStart canvas_at_start_from_surface(Gfx::PaintingSurface const& surface)
{
    return {
        .matrix = surface.paint_matrix(),
        .clip_bounds = surface.device_clip(),
        .allows_lcd_text = false,
    };
}

#ifdef ENABLE_THORVG_GL
// Reuse GlCanvas instances on the compositor thread so OpenGL shaders are not recompiled per tile.
// Initialized after thorvg_runtime_ready(), so C++ thread_local reverse destruction destroys these
// canvases before tvg::Initializer::term().
static Vector<std::unique_ptr<tvg::GlCanvas>>& gl_canvas_pool()
{
    static thread_local Vector<std::unique_ptr<tvg::GlCanvas>> pool;
    return pool;
}
#endif

struct DisplayListPlayerThorVG::Impl {
    AK_ALLOC_WITH_KMALLOC;
    struct State {
        tvg::Scene* scene {};
        Gfx::FloatMatrix4x4 matrix;
        bool hidden {};
    };
    struct FoundImage {
        Replay::FfiImageSource source {};
        u32 const* data { nullptr };
        size_t pitch { 0 };
        int width { 0 };
        int height { 0 };
        tvg::ColorSpace format { tvg::ColorSpace::ARGB8888 };
        tvg::Picture* cached_video_picture { nullptr };
        Gfx::IntSize visible_size {};
        Gfx::PaintingSurface const* locked_surface { nullptr };
    };

    DisplayListPlayerThorVG* owner { nullptr };
    Vector<State> stack;
    State state;
    Replay::CanvasAtStart start {};
    Gfx::IntSize surface_size {};
    std::unique_ptr<tvg::SwCanvas> software_canvas;
    tvg::Canvas* canvas { nullptr };
#ifdef ENABLE_THORVG_GL
    std::unique_ptr<tvg::GlCanvas> gl_canvas;
    ThorVGGLTarget const* gl_target { nullptr };
#endif
    DrawnFonts const* fonts {};
    DrawnImageFrames const* images {};
    CurrentVideoFrame current_video_frame;
    std::unique_ptr<tvg::Picture, decltype(&tvg::Paint::rel)> video_picture { nullptr, &tvg::Paint::rel };
    u64 video_frame_sender_id {};
    u64 video_frame_id {};
    Gfx::IntSize video_visible_size {};
    unsigned glyphs_painted {};
    bool has_draws {};

    void open(Gfx::PaintingSurface& surface, Replay::CanvasAtStart const& canvas_at_start)
    {
        auto* bitmap = surface.backing_bitmap();
        VERIFY(bitmap && thorvg_runtime_ready());
        surface.notify_content_will_change();
        start = canvas_at_start;
        surface_size = bitmap->size();
#ifdef ENABLE_THORVG_GL
        gl_target = surface.gl_target();
        if (gl_target) {
            auto& pool = gl_canvas_pool();
            if (!pool.is_empty())
                gl_canvas = pool.take_last();
            else
                gl_canvas.reset(tvg::GlCanvas::gen());
            VERIFY(gl_canvas && gl_target->bind(*gl_canvas));
            canvas = gl_canvas.get();
        } else
#endif
        {
            software_canvas.reset(tvg::SwCanvas::gen());
            VERIFY(software_canvas && software_canvas->target(bitmap->begin(), bitmap->pitch() / 4, bitmap->width(), bitmap->height(), pixel_format(bitmap->format(), bitmap->alpha_type())) == tvg::Result::Success);
            canvas = software_canvas.get();
        }
        state = { tvg::Scene::gen(), canvas_at_start.matrix, false };
        auto clip = canvas_at_start.clip_bounds.intersected(bitmap->rect());
#ifdef ENABLE_THORVG_GL
        if (gl_target) {
            // GL row zero is the bottom of its viewport and the first row of the shared bitmap.
            state.scene->transform({ 1, 0, 0, 0, -1, static_cast<float>(bitmap->height()), 0, 0, 1 });
            clip.set_y(bitmap->height() - clip.bottom());
        }
#endif
        if (clip.is_empty())
            state.hidden = true;
        else
            VERIFY(canvas->viewport(clip.x(), clip.y(), clip.width(), clip.height()) == tvg::Result::Success);
        VERIFY(canvas->add(state.scene) == tvg::Result::Success);
    }

    void finish()
    {
        if (!canvas)
            return;
        VERIFY(stack.is_empty());
        if (has_draws) {
            auto status = canvas->draw(false);
            if (status != tvg::Result::Success)
                dbgln("ThorVG page draw failed ({})", static_cast<int>(status));
            auto sync_status = canvas->sync();
            if (sync_status != tvg::Result::Success)
                dbgln("ThorVG page sync failed ({})", static_cast<int>(sync_status));
#ifdef ENABLE_THORVG_GL
            if (gl_target)
                gl_target->finish_paint(status == tvg::Result::Success && sync_status == tvg::Result::Success);
#endif
        }
#ifdef ENABLE_THORVG_GL
        if (gl_target) {
            gl_canvas->remove();
            gl_canvas_pool().append(move(gl_canvas));
            gl_target = nullptr;
        }
#endif
        software_canvas.reset();
        canvas = nullptr;
        state = {};
        has_draws = false;
    }

    void scope(bool hide = false)
    {
        stack.append(state);
        state.hidden |= hide;
    }
    void pop() { state = stack.take_last(); }

    void group(float opacity = 1, tvg::BlendMethod blend = tvg::BlendMethod::Normal)
    {
        scope();
        if (state.hidden)
            return;
        auto* scene = tvg::Scene::gen();
        scene->blend(blend);
        scene->opacity(static_cast<u8>(clamp(opacity, 0.f, 1.f) * 255 + .5f));
        VERIFY(state.scene->add(scene) == tvg::Result::Success);
        state.scene = scene;
    }

    void begin_mask_content(Gfx::MaskKind kind)
    {
        scope();
        if (state.hidden)
            return;
        auto* mask = tvg::Scene::gen();
        VERIFY(state.scene->mask(mask, kind == Gfx::MaskKind::Luminance ? tvg::MaskMethod::Luma : tvg::MaskMethod::Alpha) == tvg::Result::Success);
        state.scene = mask;
    }

    void clip(tvg::Shape* shape, bool apply_matrix = true)
    {
        if (!shape || state.hidden || (apply_matrix && !can_transform(state.matrix))) {
            if (shape)
                tvg::Paint::rel(shape);
            state.hidden = true;
            return;
        }
        if (apply_matrix)
            shape->transform(tvg_matrix(state.matrix));
        VERIFY(state.scene->clip(shape) == tvg::Result::Success);
    }

    // Unlike push_clip, clip_path_bytes modifies the current saved state without pushing a new stack frame.
    void inline_clip(tvg::Shape* shape)
    {
        if (!shape || state.hidden || !can_transform(state.matrix)) {
            if (shape)
                tvg::Paint::rel(shape);
            state.hidden = true;
            return;
        }
        auto* scene = tvg::Scene::gen();
        shape->transform(tvg_matrix(state.matrix));
        VERIFY(scene->clip(shape) == tvg::Result::Success);
        VERIFY(state.scene->add(scene) == tvg::Result::Success);
        state.scene = scene;
    }

    bool add(tvg::Paint* paint, Gfx::FloatMatrix4x4 const& m)
    {
        if (state.hidden || !can_transform(m) || paint->transform(tvg_matrix(m)) != tvg::Result::Success || state.scene->add(paint) != tvg::Result::Success) {
            tvg::Paint::rel(paint);
            return false;
        }
        has_draws = true;
        return true;
    }

    static tvg::Fill* make_gradient(Replay::Gradient const& g, float opacity)
    {
        auto count = min(g.colors.size(), g.positions.size());
        if (count == 0)
            return nullptr;
        std::unique_ptr<tvg::Fill> fill;
        switch (g.kind) {
        case Replay::GradientKind::Linear: {
            auto linear = std::unique_ptr<tvg::LinearGradient>(tvg::LinearGradient::gen());
            linear->linear(g.start_point.x(), g.start_point.y(), g.end_point.x(), g.end_point.y());
            fill = move(linear);
            break;
        }
        case Replay::GradientKind::TwoCircleRadial: {
            auto radial = std::unique_ptr<tvg::RadialGradient>(tvg::RadialGradient::gen());
            radial->radial(g.end_point.x(), g.end_point.y(), g.end_radius, g.start_point.x(), g.start_point.y(), g.start_radius);
            fill = move(radial);
            break;
        }
        case Replay::GradientKind::Sweep:
            return nullptr;
        }
        if (!fill)
            return nullptr;
        Vector<tvg::Fill::ColorStop, 8> stops;
        stops.ensure_capacity(count);
        for (size_t i = 0; i < count; ++i) {
            auto color = g.colors[i];
            auto alpha = static_cast<u8>(clamp(color.alpha() * opacity, 0.f, 255.f) + .5f);
            stops.unchecked_append({ g.positions[i], color.red(), color.green(), color.blue(), alpha });
        }
        if (fill->colorStops(stops.data(), stops.size()) != tvg::Result::Success)
            return nullptr;
        fill->spread(spread_method(g.spread_method));
        if (g.transform.has_value())
            fill->transform(tvg_matrix(g.transform.value()));
        return fill.release();
    }

    static bool apply_paint_to_shape(tvg::Shape& shape, Replay::FfiPaint const& paint, Replay::Stroke const* stroke)
    {
        float opacity = clamp(paint.opacity, 0.f, 1.f);
        shape.blend(blend_method(paint.compositing_and_blending_operator));

        if (stroke) {
            if (stroke->thickness <= 0)
                return false;
            shape.fill(0, 0, 0, 0);
            shape.strokeWidth(stroke->thickness);
            constexpr tvg::StrokeCap caps[] = { tvg::StrokeCap::Butt, tvg::StrokeCap::Round, tvg::StrokeCap::Square };
            constexpr tvg::StrokeJoin joins[] = { tvg::StrokeJoin::Miter, tvg::StrokeJoin::Round, tvg::StrokeJoin::Bevel };
            shape.strokeCap(caps[to_underlying(stroke->cap_style)]);
            shape.strokeJoin(joins[to_underlying(stroke->join_style)]);
            shape.strokeMiterlimit(stroke->miter_limit);
            if (!stroke->dash_array.is_empty())
                shape.strokeDash(stroke->dash_array.data(), stroke->dash_array.size(), stroke->dash_offset);
        }

        switch (paint.source_kind) {
        case Replay::PaintSourceKind::Color: {
            auto color = paint.color;
            auto alpha = static_cast<u8>(clamp(color.alpha() * opacity, 0.f, 255.f) + .5f);
            if (stroke)
                shape.strokeFill(color.red(), color.green(), color.blue(), alpha);
            else
                shape.fill(color.red(), color.green(), color.blue(), alpha);
            return true;
        }
        case Replay::PaintSourceKind::Gradient: {
            auto* fill = make_gradient(paint.gradient, opacity);
            if (!fill)
                return false;
            if (stroke)
                shape.strokeFill(fill);
            else
                shape.fill(fill);
            return true;
        }
        case Replay::PaintSourceKind::ImageFramePattern:
        case Replay::PaintSourceKind::RasterPattern:
            return false;
        }
        return false;
    }

    tvg::Shape* make_shape(Replay::FfiShape const& shape, bool& uses_device_matrix)
    {
        uses_device_matrix = false;
        switch (shape.kind) {
        case Replay::ShapeKind::EverythingInsideClip: {
            uses_device_matrix = true;
            auto* s = tvg::Shape::gen();
            s->appendRect(0, 0, surface_size.width(), surface_size.height(), 0, 0);
            return s;
        }
        case Replay::ShapeKind::Rect:
            return rounded_rect(shape.rect);
        case Replay::ShapeKind::Path:
            return decoded_shape(shape.path_bytes, shape.winding_rule);
        case Replay::ShapeKind::Line: {
            auto* s = tvg::Shape::gen();
            s->moveTo(shape.from.x(), shape.from.y());
            s->lineTo(shape.to.x(), shape.to.y());
            return s;
        }
        case Replay::ShapeKind::Ellipse: {
            auto* s = tvg::Shape::gen();
            s->appendCircle(shape.rect.center().x(), shape.rect.center().y(), shape.rect.width() / 2, shape.rect.height() / 2);
            return s;
        }
        case Replay::ShapeKind::RoundedRect: {
            auto* s = tvg::Shape::gen();
            append_rounded_rect(*s, shape.rounded_rect);
            return s;
        }
        case Replay::ShapeKind::RoundedRectRing: {
            auto* s = tvg::Shape::gen();
            append_rounded_rect(*s, shape.rounded_rect);
            append_rounded_rect(*s, shape.inner_rounded_rect);
            s->fillRule(tvg::FillRule::EvenOdd);
            return s;
        }
        case Replay::ShapeKind::SpreadPath:
            if (shape.cut_out_of.has_value())
                return nullptr;
            return decoded_shape(shape.path_bytes, shape.winding_rule);
        }
        return nullptr;
    }

    void draw_shape(Replay::FfiShape const& shape, Replay::FfiPaint const& paint, Replay::Stroke const* stroke)
    {
        if (state.hidden)
            return;
        bool uses_device_matrix = false;
        auto* tvg_shape = make_shape(shape, uses_device_matrix);
        if (!tvg_shape)
            return;
        if (!apply_paint_to_shape(*tvg_shape, paint, stroke)) {
            tvg::Paint::rel(tvg_shape);
            return;
        }
        add(tvg_shape, uses_device_matrix ? Gfx::FloatMatrix4x4::identity() : state.matrix);
    }

    void draw_glyph_run(Replay::GlyphRunDraw const& draw, Replay::FfiPaint const& paint)
    {
        if (state.hidden || !fonts || !fonts->contains(draw.font_id) || draw.glyphs.is_empty() || !(draw.scale > 0))
            return;
        auto const& font = fonts->font(draw.font_id);
        if (font.is_invisible())
            return;
        Vector<u32, 32> glyph_ids;
        glyph_ids.ensure_capacity(draw.glyphs.size());
        for (auto const& glyph : draw.glyphs)
            glyph_ids.unchecked_append(glyph.glyph_id);
        auto ascent = font.pixel_metrics().ascent;
        auto hscale = draw.horizontal_scale > 0 ? draw.horizontal_scale : 1.f;
        auto base = multiply(state.matrix, translate(draw.baseline_start.x(), draw.baseline_start.y()));
        Replay::Stroke stroke {};
        Replay::Stroke const* stroke_ptr = nullptr;
        if (draw.stroke_width > 0) {
            stroke.thickness = draw.stroke_width / draw.scale;
            stroke.miter_limit = 4;
            stroke_ptr = &stroke;
        }
        Gfx::with_glyph_outlines(font, glyph_ids.span(), [&](size_t i, Gfx::PathData const& outline) {
            if (outline.verbs.is_empty())
                return;
            auto* glyph_shape = thorvg_shape(outline, outline.winding_rule);
            if (!glyph_shape)
                return;
            if (!apply_paint_to_shape(*glyph_shape, paint, stroke_ptr)) {
                tvg::Paint::rel(glyph_shape);
                return;
            }
            auto position = multiply(multiply(base, scale_by(draw.scale * hscale, draw.scale)), translate(draw.glyphs[i].position.x(), draw.glyphs[i].position.y() + ascent));
            if (add(glyph_shape, position))
                ++glyphs_painted;
        });
    }

    void bounds_of_glyph_run(Replay::GlyphRunDraw const& draw, Gfx::FloatRect& out_bounds)
    {
        if (!fonts || !fonts->contains(draw.font_id) || draw.glyphs.is_empty() || !(draw.scale > 0))
            return;
        auto const& font = fonts->font(draw.font_id);
        if (font.is_invisible())
            return;
        Vector<u32, 32> glyph_ids;
        glyph_ids.ensure_capacity(draw.glyphs.size());
        for (auto const& glyph : draw.glyphs)
            glyph_ids.unchecked_append(glyph.glyph_id);
        auto ascent = font.pixel_metrics().ascent;
        auto hscale = draw.horizontal_scale > 0 ? draw.horizontal_scale : 1.f;
        bool has_point = false;
        float min_x = 0, min_y = 0, max_x = 0, max_y = 0;
        Gfx::with_glyph_outlines(font, glyph_ids.span(), [&](size_t i, Gfx::PathData const& outline) {
            auto ox = draw.baseline_start.x() + draw.glyphs[i].position.x() * hscale * draw.scale;
            auto oy = draw.baseline_start.y() + (draw.glyphs[i].position.y() + ascent) * draw.scale;
            for (auto const& pt : outline.points) {
                float x = ox + pt.x() * hscale * draw.scale;
                float y = oy + pt.y() * draw.scale;
                if (!has_point) {
                    min_x = max_x = x;
                    min_y = max_y = y;
                    has_point = true;
                } else {
                    min_x = min(min_x, x);
                    min_y = min(min_y, y);
                    max_x = max(max_x, x);
                    max_y = max(max_y, y);
                }
            }
        });
        if (has_point)
            out_bounds = { min_x, min_y, max_x - min_x, max_y - min_y };
    }

    static tvg::Picture* copy_picture(u32 const* data, size_t pitch, Gfx::IntRect area, tvg::ColorSpace format)
    {
        auto* copy = static_cast<u32*>(calloc(static_cast<size_t>(area.width()) * area.height(), sizeof(u32)));
        if (!copy)
            return nullptr;
        for (int y = 0; y < area.height(); ++y)
            memcpy(copy + static_cast<size_t>(y) * area.width(), data + (area.y() + y) * pitch + area.x(), area.width() * sizeof(u32));
        auto* image = tvg::Picture::gen();
        if (image->load(copy, area.width(), area.width(), area.height(), format, false) != tvg::Result::Success) {
            free(copy);
            tvg::Paint::rel(image);
            return nullptr;
        }
        return image;
    }

    void draw_picture(tvg::Paint* image, Gfx::FloatRect src, Gfx::FloatRect dst, float opacity = 1.f, tvg::BlendMethod blend = tvg::BlendMethod::Normal, Gfx::FloatMatrix4x4 const* custom_matrix = nullptr)
    {
        group(opacity, blend);
        if (custom_matrix)
            state.matrix = *custom_matrix;
        clip(rounded_rect(dst));
        auto m = multiply(state.matrix, map_rect(src, dst));
        add(image, m);
        pop();
    }

    void pixels(u32 const* data, size_t pitch, int w, int h, tvg::ColorSpace format, Gfx::FloatRect src, Gfx::FloatRect dst, tvg::FilterMethod filter = tvg::FilterMethod::Bilinear, float opacity = 1.f, tvg::BlendMethod blend = tvg::BlendMethod::Normal, Gfx::FloatMatrix4x4 const* custom_matrix = nullptr)
    {
        if (state.hidden || src.is_empty() || dst.is_empty() || !data)
            return;
        auto bounds = Gfx::FloatRect(0, 0, w, h);
        auto clipped_src = src.intersected(bounds);
        if (clipped_src.is_empty())
            return;
        if (clipped_src != src) {
            auto sx = dst.width() / src.width();
            auto sy = dst.height() / src.height();
            dst = {
                dst.x() + (clipped_src.x() - src.x()) * sx,
                dst.y() + (clipped_src.y() - src.y()) * sy,
                clipped_src.width() * sx,
                clipped_src.height() * sy,
            };
            src = clipped_src;
        }
        auto area = Gfx::enclosing_int_rect(src).intersected({ 0, 0, w, h });
        if (area.is_empty())
            return;
        if (auto* image = copy_picture(data, pitch, area, format)) {
            image->filter(filter);
            src.translate_by(-area.x(), -area.y());
            draw_picture(image, src, dst, opacity, blend, custom_matrix);
        }
    }

    void with_image(Replay::FfiImageSource const& source, void (*use_image)(void*, void const*), void* use_context)
    {
        FoundImage found { .source = source };
        switch (source.kind) {
        case Replay::ImageSourceKind::ImageFrame: {
            if (!images || !images->contains(source.image_frame.id))
                return;
            auto const& frame = images->image_frame(source.image_frame.id).frame();
            found.data = reinterpret_cast<u32 const*>(frame.pixels().data());
            found.pitch = frame.pitch() / 4;
            found.width = frame.width();
            found.height = frame.height();
            found.format = pixel_format(frame.format(), frame.alpha_type());
            found.visible_size = { found.width, found.height };
            use_image(use_context, &found);
            return;
        }
        case Replay::ImageSourceKind::VideoSink: {
            if (!current_video_frame)
                return;
            auto frame = current_video_frame(source.video_sink_handle);
            if (!frame.has_value())
                return;
            auto const& view = frame->view();
            if (!video_picture || view.sender_id != video_frame_sender_id || view.id != video_frame_id) {
                auto bitmap_or_error = bitmap_of(view);
                if (bitmap_or_error.is_error())
                    return;
                auto const& bitmap = *bitmap_or_error.value();
                auto visible = size_of(view);
                auto area = Gfx::IntRect(0, 0, min(visible.width(), bitmap.width()), min(visible.height(), bitmap.height()));
                if (area.is_empty())
                    return;
                video_picture.reset(copy_picture(bitmap.begin(), bitmap.pitch() / 4, area, pixel_format(bitmap.format(), bitmap.alpha_type())));
                if (!video_picture)
                    return;
                video_frame_sender_id = view.sender_id;
                video_frame_id = view.id;
                video_visible_size = area.size();
            }
            found.cached_video_picture = video_picture.get();
            found.width = video_visible_size.width();
            found.height = video_visible_size.height();
            found.visible_size = video_visible_size;
            use_image(use_context, &found);
            return;
        }
        case Replay::ImageSourceKind::Surface: {
            if (!source.surface)
                return;
            auto const& surface = *static_cast<Gfx::PaintingSurface const*>(source.surface);
#ifdef ENABLE_THORVG_GL
            ScopedThorVGPixelAccess access(surface.gl_target(), true);
#endif
            auto* bmp = surface.backing_bitmap();
            if (!bmp)
                return;
            found.data = bmp->begin();
            found.pitch = bmp->pitch() / 4;
            found.width = bmp->width();
            found.height = bmp->height();
            found.format = pixel_format(bmp->format(), bmp->alpha_type());
            found.visible_size = bmp->size();
            use_image(use_context, &found);
            return;
        }
        case Replay::ImageSourceKind::Canvas:
        case Replay::ImageSourceKind::HeldVideoFrame:
            return;
        }
    }

    void draw_image(FoundImage const& found, Replay::ImageDraw const& draw)
    {
        if (state.hidden || draw.dst_rect.is_empty())
            return;
        auto src = draw.src_rect.value_or(Gfx::FloatRect(0, 0, found.visible_size.width(), found.visible_size.height()));
        if (src.is_empty())
            return;
        auto filter = filter_method(draw.scaling_mode);
        auto blend = blend_method(draw.compositing_and_blending_operator);
        if (found.cached_video_picture) {
            auto* copy = static_cast<tvg::Picture*>(found.cached_video_picture->duplicate());
            copy->filter(filter);
            draw_picture(copy, src, draw.dst_rect, draw.opacity, blend);
            return;
        }
        pixels(found.data, found.pitch, found.width, found.height, found.format, src, draw.dst_rect, filter, draw.opacity, blend);
    }

    void surface(Gfx::PaintingSurface const& surface, Gfx::FloatRect src, Gfx::FloatRect dst, bool filtered = false)
    {
#ifdef ENABLE_THORVG_GL
        ScopedThorVGPixelAccess access(surface.gl_target(), true);
#endif
        if (auto* bmp = surface.backing_bitmap())
            pixels(bmp->begin(), bmp->pitch() / 4, bmp->width(), bmp->height(), pixel_format(bmp->format(), bmp->alpha_type()), src, dst, filtered ? tvg::FilterMethod::Bilinear : tvg::FilterMethod::Nearest);
    }

    void* make_raster(Gfx::IntSize size, Replay::CanvasAtStart const& canvas_at_start, void (*paint)(void*, Replay::FfiRasterPainter*), void* paint_context)
    {
        if (size.is_empty())
            return nullptr;
        auto bitmap_or_error = Gfx::Bitmap::create(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied, size);
        if (bitmap_or_error.is_error())
            return nullptr;
        auto bitmap = bitmap_or_error.release_value();
        __builtin_memset(bitmap->scanline_u8(0), 0, bitmap->size_in_bytes());
        auto raster_surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap);
        DisplayListPlayerThorVG sub_player;
        auto sub_painter = sub_player.begin(*raster_surface, canvas_at_start, *fonts, images);
        paint(paint_context, &sub_painter);
        sub_player.end();
        return &bitmap.leak_ref();
    }

    void draw_raster(Gfx::Bitmap const& raster, Replay::RasterDraw const& draw)
    {
        if (state.hidden || draw.source_rect.is_empty() || draw.destination_rect.is_empty())
            return;
        auto identity = Gfx::FloatMatrix4x4::identity();
        pixels(raster.begin(), raster.pitch() / 4, raster.width(), raster.height(),
            pixel_format(raster.format(), raster.alpha_type()),
            Gfx::FloatRect(draw.source_rect), draw.destination_rect,
            draw.filtered ? tvg::FilterMethod::Bilinear : tvg::FilterMethod::Nearest,
            1.f, tvg::BlendMethod::Normal, &identity);
    }

    Replay::FfiRasterPainter callbacks();
};

Replay::FfiRasterPainter DisplayListPlayerThorVG::Impl::callbacks()
{
    auto impl_of = [](void* context) -> Impl& {
        return *static_cast<DisplayListPlayerThorVG*>(context)->m_impl;
    };
    (void)impl_of;
    return {
        .context = owner,
        .start = start,
#ifdef ENABLE_THORVG_GL
        .paints_on_gpu = gl_target != nullptr,
#else
        .paints_on_gpu = false,
#endif
        .set_matrix = [](void* c, Gfx::FloatMatrix4x4 const* m) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->state.matrix = *m; },
        .push_clip = [](void* c, ReplayClip const* clip) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            p.group();
            if (clip->mode == ClipMode::Intersect)
                p.clip(rounded_rect(Gfx::FloatRect(clip->rect), clip->corner_radii));
            else
                p.state.hidden = true; },
        .push_clip_path = [](void* c, Gfx::FFI::PathGeometryData const* geometry, u64, Gfx::WindingRule rule) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            p.group();
            p.clip(thorvg_shape(Gfx::PathData::from_ffi(*geometry), rule)); },
        .push_layer = [](void* c, ReplayLayer const* layer) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            if (layer->blend_mode == Gfx::CompositingAndBlendingOperator::DestinationIn) {
                p.begin_mask_content(layer->color_filter == LayerColorFilter::LuminanceToAlpha ? Gfx::MaskKind::Luminance : Gfx::MaskKind::Alpha);
                return;
            }
            p.group(layer->opacity, blend_method(layer->blend_mode)); },
        .pop = [](void* c) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->pop(); },
        .push_device_space_plane_clip = [](void* c, Gfx::FloatVector3 const* vertices, size_t count) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            if (count < 3) {
                p.scope(true);
                return;
            }
            p.group();
            auto* poly = tvg::Shape::gen();
            poly->moveTo(vertices[0].x, vertices[0].y);
            for (size_t i = 1; i < count; ++i)
                poly->lineTo(vertices[i].x, vertices[i].y);
            poly->close();
            p.clip(poly, false); },
        .push_transform = [](void* c, Gfx::AffineTransform const* t) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            p.scope();
            p.state.matrix = multiply(p.state.matrix, affine_to_matrix(*t)); },
        .push = [](void* c) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->scope(); },
        .clip_path_bytes = [](void* c, u8 const* bytes, size_t n, Gfx::WindingRule rule, ClipMode mode) {
            auto& p = *static_cast<DisplayListPlayerThorVG*>(c)->m_impl;
            if (mode == ClipMode::Intersect)
                p.inline_clip(decoded_shape({ bytes, n }, rule));
            else
                p.state.hidden = true; },
        .draw_glyph_run = [](void* c, Replay::GlyphRunDraw const* draw, Replay::FfiPaint const* paint) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->draw_glyph_run(*draw, *paint); },
        .bounds_of_glyph_run = [](void* c, Replay::GlyphRunDraw const* draw, Gfx::FloatRect* bounds) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->bounds_of_glyph_run(*draw, *bounds); },
        .with_image = [](void* c, Replay::FfiImageSource const* source, void (*use_image)(void*, void const*), void* use_context) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->with_image(*source, use_image, use_context); },
        .draw_image = [](void* c, void const* image, Replay::ImageDraw const* draw) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->draw_image(*static_cast<FoundImage const*>(image), *draw); },
        .make_raster = [](void* c, Gfx::IntSize size, Replay::CanvasAtStart const* canvas_at_start, void (*paint)(void*, Replay::FfiRasterPainter*), void* paint_context) -> void* { return static_cast<DisplayListPlayerThorVG*>(c)->m_impl->make_raster(size, *canvas_at_start, paint, paint_context); },
        .draw_raster = [](void* c, void* raster, Replay::RasterDraw const* draw) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->draw_raster(*static_cast<Gfx::Bitmap const*>(raster), *draw); },
        .fill = [](void* c, Replay::FfiShape const* shape, Replay::FfiPaint const* paint) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->draw_shape(*shape, *paint, nullptr); },
        .stroke = [](void* c, Replay::FfiShape const* shape, Replay::Stroke const* stroke, Replay::FfiPaint const* paint) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->draw_shape(*shape, *paint, stroke); },
        .release_raster = [](void* raster) { static_cast<Gfx::Bitmap*>(raster)->unref(); },
        .draw_surface = [](void* c, Replay::SurfaceDraw const* d) { static_cast<DisplayListPlayerThorVG*>(c)->m_impl->surface(*static_cast<Gfx::PaintingSurface const*>(d->surface), Gfx::FloatRect(d->source_rect), Gfx::FloatRect(d->target_rect), d->filtered); },
    };
}

DisplayListPlayerThorVG::DisplayListPlayerThorVG()
    : m_impl(make<Impl>())
{
    m_impl->owner = this;
}

DisplayListPlayerThorVG::~DisplayListPlayerThorVG()
{
    end();
}

Replay::FfiRasterPainter DisplayListPlayerThorVG::begin(Gfx::PaintingSurface& surface, Replay::CanvasAtStart const& canvas_at_start, DrawnFonts const& fonts, DrawnImageFrames const* images, CurrentVideoFrame current_video_frame)
{
    m_impl->open(surface, canvas_at_start);
    m_impl->fonts = &fonts;
    m_impl->images = images;
    m_impl->current_video_frame = move(current_video_frame);
    return m_impl->callbacks();
}

Replay::FfiRasterPainter DisplayListPlayerThorVG::begin(Gfx::PaintingSurface& surface, DrawnFonts const& fonts, DrawnImageFrames const* images, CurrentVideoFrame current_video_frame)
{
    return begin(surface, canvas_at_start_from_surface(surface), fonts, images, move(current_video_frame));
}

void DisplayListPlayerThorVG::end()
{
    if (!m_impl->canvas)
        return;
    m_impl->finish();
    m_impl->current_video_frame = nullptr;
    static bool s_reported_text = false;
    if (m_impl->glyphs_painted && !s_reported_text) {
        dbgln("ThorVG painted {} positioned glyphs into the page bitmap", m_impl->glyphs_painted);
        s_reported_text = true;
    }
    m_impl->glyphs_painted = 0;
}

void DisplayListPlayerThorVG::clear(Gfx::PaintingSurface& surface, Replay::CanvasAtStart const& canvas_at_start, Gfx::Color color)
{
    auto area = canvas_at_start.clip_bounds.intersected(surface.rect());
    if (area.is_empty())
        return;
#ifdef ENABLE_THORVG_GL
    if (auto* target = surface.gl_target()) {
        target->clear(area, color);
        return;
    }
#endif
    auto& bitmap = *surface.backing_bitmap();
    surface.notify_content_will_change();
    color.set_alpha(color.alpha(), bitmap.alpha_type());
    bitmap.set_pixel(area.left(), area.top(), color);
    auto value = bitmap.scanline(area.top())[area.left()];
    for (int y = area.top(); y < area.bottom(); ++y)
        std::fill_n(bitmap.scanline(y) + area.left(), area.width(), value);
}

void DisplayListPlayerThorVG::clear(Gfx::PaintingSurface& surface, Gfx::Color color)
{
    clear(surface, canvas_at_start_from_surface(surface), color);
}

bool DisplayListPlayerThorVG::blit(Gfx::PaintingSurface& target, Replay::CanvasAtStart const& target_start, Gfx::PaintingSurface const& source, Gfx::IntRect src, Gfx::IntRect dst, bool replace, bool filtered)
{
#ifdef ENABLE_THORVG_GL
    // The tile compositor's Source copies have integer device coordinates. Keep the whole copy on the GPU.
    if (replace && !filtered && &target != &source && target.gl_target() && source.gl_target() && is_identity(target_start.matrix) && source.rect().contains(src) && src.size() == dst.size()) {
        target.gl_target()->copy_from(*source.gl_target(), src, dst, target_start.clip_bounds);
        return true;
    }
#endif
    Impl painter;
    painter.open(target, target_start);
    painter.surface(source, Gfx::FloatRect(src), Gfx::FloatRect(dst), filtered);
    if (replace) {
        auto transformed_dst = map_rect_to_int(target_start.matrix, Gfx::FloatRect(dst));
        Replay::CanvasAtStart clear_start {
            .matrix = Gfx::FloatMatrix4x4::identity(),
            .clip_bounds = target_start.clip_bounds.intersected(transformed_dst),
            .allows_lcd_text = false,
        };
        clear(target, clear_start, Gfx::Color::Transparent);
    }
    painter.finish();
    return true;
}

bool DisplayListPlayerThorVG::blit(Gfx::PaintingSurface& target, Gfx::PaintingSurface const& source, Gfx::IntRect src, Gfx::IntRect dst, bool replace, bool filtered)
{
    return blit(target, canvas_at_start_from_surface(target), source, src, dst, replace, filtered);
}

}

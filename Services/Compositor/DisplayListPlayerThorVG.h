/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <Compositor/DrawnResources.h>
#include <Compositor/Forward.h>
#include <Compositor/VideoFrameView.h>
#include <LibCompositing/RustFFI.h>
#include <LibMedia/VideoSinkHandle.h>

namespace Compositor {

class DisplayListPlayerThorVG {
public:
    AK_ALLOC_WITH_KMALLOC;
    DisplayListPlayerThorVG();
    ~DisplayListPlayerThorVG();
    static void set_enabled(bool);
    static bool enabled();
    using CurrentVideoFrame = Function<Optional<RetainedVideoFrame>(Media::VideoSinkHandle)>;
    Compositing::RustFFI::FfiRasterPainter begin(Gfx::PaintingSurface&, Compositing::RustFFI::CanvasAtStart const&, DrawnFonts const&, DrawnImageFrames const*, CurrentVideoFrame = {});
    Compositing::RustFFI::FfiRasterPainter begin(Gfx::PaintingSurface&, DrawnFonts const&, DrawnImageFrames const*, CurrentVideoFrame = {});
    void end();

    static void clear(Gfx::PaintingSurface&, Compositing::RustFFI::CanvasAtStart const&, Gfx::Color);
    static void clear(Gfx::PaintingSurface&, Gfx::Color);
    static bool blit(Gfx::PaintingSurface&, Compositing::RustFFI::CanvasAtStart const&, Gfx::PaintingSurface const&, Gfx::IntRect src, Gfx::IntRect dst, bool replace, bool filtered = false);
    static bool blit(Gfx::PaintingSurface&, Gfx::PaintingSurface const&, Gfx::IntRect src, Gfx::IntRect dst, bool replace, bool filtered = false);

private:
    struct Impl;
    NonnullOwnPtr<Impl> m_impl;
};

}

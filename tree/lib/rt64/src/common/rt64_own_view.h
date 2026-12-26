//
// RT64
//

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace RT64 {
    // Own view: present one tagged view of a split-screen frame (the local player's pane) instead of the whole frame.
    //
    // Host presentation only. The settings are written by the host application and read once per display list (the copy
    // travels with the workload, so one frame is always judged with one set of values). Nothing here is written to guest
    // memory, and display list processing never branches on it: the frame is recorded exactly as without it. The
    // settings only change (a) the aspect ratio and the resolution the recorded frame is rendered with, (b) where some
    // recorded draw calls land on the render target (a zoom of the tagged projections about the centre of their
    // viewport; the rectangles of a section drawn over the whole frame are moved into the view) or whether they are
    // submitted at all, and (c) which rectangle of the finished render target the present queue shows.
    struct OwnViewSettings {
        // Own view is configured. Without a tagged projection in the frame (menus, loading, a race the local player has
        // no pane in) the frame is shown as a centred rectangle no narrower than minAspect (see below).
        bool enabled = false;
        // Matrix group ids (gEXMatrixGroup with G_MTX_PROJECTION) of the local view's perspective projections. 0: none.
        uint32_t matrixId = 0;
        uint32_t matrixIdAlt = 0;
        // Matrix group ids of the other views' perspective projections (0: unused entry). While a frame is shown as the
        // local view their draw calls cannot be seen and are not submitted to the GPU.
        static const uint32_t OtherMatrixIdCount = 8;
        uint32_t otherMatrixIds[OtherMatrixIdCount] = {};
        // Aspect ratio the frame is rendered with (0: the aspect ratio option decides) and the aspect ratio extended
        // origins reach (0: the extended aspect ratio option decides). The application passes the values the game's own
        // layout code was given, so the picture agrees with it whatever the window's shape is.
        float frameAspect = 0.0f;
        float hudAspect = 0.0f;
        // A frame without a tagged projection is shown as the centred rectangle of the window's aspect ratio, but never
        // narrower than this (0: such frames are always shown whole).
        float minAspect = 0.0f;
        // The camera the local view is normalised to: tan(vertical fov / 2) at referenceAspect. A view narrower than
        // referenceAspect keeps the reference's horizontal field of view, a wider one its vertical field of view. Only
        // ever narrows what the tagged projection shows (the game culled for the wider one). 0: never zoom.
        float referenceTanHalfFovY = 0.0f;
        float referenceAspect = 4.0f / 3.0f;
        // Raise the internal resolution while a view is shown so that it has as many rows as the whole frame would.
        bool supersample = true;
    };

    // What the renderer did, for the host application's status only (relaxed counters, never read by the renderer).
    struct OwnViewCounters {
        std::atomic<uint64_t> viewFrames{ 0 };     // rendered frames shown as the local view
        std::atomic<uint64_t> wholeFrames{ 0 };    // rendered frames without a local view (shown whole or centred)
        std::atomic<uint64_t> heldFrames{ 0 };     // of viewFrames: the view drew nothing and the last rectangle was kept
        std::atomic<uint32_t> lastRect[4] = {};    // last local view, in 1/10000 of the frame: left, top, right, bottom
        std::atomic<uint32_t> lastZoom{ 1000 };    // last zoom of the local view, in 1/1000
        std::atomic<uint32_t> lastScale{ 1 };      // last internal resolution factor
        std::atomic<uint32_t> lastSkipped{ 0 };    // draw calls left out of the last frame shown as the view
        std::atomic<uint32_t> lastMoved{ 0 };      // rectangles of whole-frame sections moved into the view in that frame
    };

    struct OwnView {
        std::mutex mutex;
        OwnViewSettings settings;
        OwnViewCounters counters;

        void set(const OwnViewSettings &newSettings) {
            const std::scoped_lock lock(mutex);
            settings = newSettings;
        }

        OwnViewSettings get() {
            const std::scoped_lock lock(mutex);
            return settings;
        }
    };

    inline OwnView &ownView() {
        static OwnView view;
        return view;
    }

    // A section of a display list: what follows one viewport alignment command (G_EX_SETVIEWPORTALIGN). A game that
    // emits one such command per viewport it draws (with the viewport's scissor right after it) thereby tells which
    // draw calls belong to a viewport that spans the whole frame and which to a pane. Recorded for every display list,
    // whatever the settings are; only the own view code reads it.
    struct OwnViewSection {
        uint32_t firstCall = 0;         // index of the first game call recorded after the command
        bool scissorSet = false;        // the scissor set first after the command, as given (10.2 fixed point, no origins)
        int32_t ulx = 0;
        int32_t uly = 0;
        int32_t lrx = 0;
        int32_t lry = 0;
        uint32_t projMatrixId = 0;      // the last projection matrix group id set inside the section (0: none)

        // Whether the section's scissor is the whole frame of this size (native pixels).
        bool coversFrame(uint32_t fbWidth, uint32_t fbHeight) const {
            return scissorSet && ((lrx - ulx) * 100 >= int32_t(fbWidth) * 4 * 98) && ((lry - uly) * 100 >= int32_t(fbHeight) * 4 * 98);
        }
    };

    // The section a game call belongs to: the last one that starts at or before it (the sections are in call order).
    inline const OwnViewSection *ownViewSectionOf(const std::vector<OwnViewSection> &sections, uint32_t callIndex) {
        const OwnViewSection *section = nullptr;
        for (const OwnViewSection &candidate : sections) {
            if (candidate.firstCall > callIndex) {
                break;
            }

            section = &candidate;
        }

        return section;
    }

    // Whether a display list set the projection of the view the settings name.
    inline bool ownViewTagSet(const OwnViewSettings &settings, const std::vector<OwnViewSection> &sections) {
        if (!settings.enabled || (settings.matrixId == 0)) {
            return false;
        }

        for (const OwnViewSection &section : sections) {
            if ((section.projMatrixId == settings.matrixId) || ((settings.matrixIdAlt != 0) && (section.projMatrixId == settings.matrixIdAlt))) {
                return true;
            }
        }

        return false;
    }

    // The last rectangle a view was drawn with (render thread only). A frame whose display list still sets the view's
    // projection but draws nothing with it (the game blanks a pane) keeps being shown as that rectangle.
    struct OwnViewLatch {
        bool valid = false;
        float left = 0.0f;              // native framebuffer pixels, as in OwnViewPresent
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        uint32_t fbWidth = 0;
        uint32_t fbHeight = 0;
        uint32_t colorAddress[2] = {};  // the color images the view was drawn to (a game alternates between two)
    };

    // The rectangle of a render target the present queue shows, in native framebuffer pixels (the units of the game's
    // 320 pixel wide framebuffer after the aspect ratio expansion is divided out). Written by the workload queue when
    // it renders into the target, read by the present queue.
    struct OwnViewPresent {
        enum class Mode : uint8_t {
            Frame,      // the whole frame (own view not configured)
            Centered,   // a centred rectangle of the window's aspect ratio, no narrower than minAspect
            View        // the rectangle below
        };

        Mode mode = Mode::Frame;
        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        float frameWidth = 0.0f;    // native size the rectangle is relative to
        float frameHeight = 0.0f;
        float minAspect = 0.0f;
    };
};

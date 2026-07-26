// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "wayland/pipewireutils.h"
#include "wayland/portalcommon.h"

#include <array>
#include <iostream>
#include <limits>
#include <utility>

namespace {

using FormatPair = std::pair<spa_video_format, spa_video_format>;

bool expect(bool condition, const char *message)
{
    if (condition) {
        return true;
    }

    std::cerr << message << '\n';
    return false;
}

} // namespace

int main()
{
    constexpr std::array<FormatPair, 8> alphaFormats{{
            {SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRx},
            {SPA_VIDEO_FORMAT_ABGR, SPA_VIDEO_FORMAT_xBGR},
            {SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_RGBx},
            {SPA_VIDEO_FORMAT_ARGB, SPA_VIDEO_FORMAT_xRGB},
            {SPA_VIDEO_FORMAT_ARGB_210LE, SPA_VIDEO_FORMAT_xRGB_210LE},
            {SPA_VIDEO_FORMAT_ABGR_210LE, SPA_VIDEO_FORMAT_xBGR_210LE},
            {SPA_VIDEO_FORMAT_RGBA_102LE, SPA_VIDEO_FORMAT_RGBx_102LE},
            {SPA_VIDEO_FORMAT_BGRA_102LE, SPA_VIDEO_FORMAT_BGRx_102LE},
    }};

    for (const auto &[withAlpha, withoutAlpha] : alphaFormats) {
        if (!expect(PipeWireutils::pipewireFormatStripAlpha(withAlpha)
                            == withoutAlpha,
                    "An alpha SHM format did not map to its byte-compatible X format")
            || !expect(PipeWireutils::pipewireFormatStripAlpha(withoutAlpha)
                               == SPA_VIDEO_FORMAT_UNKNOWN,
                       "An X format was incorrectly promoted to a format with alpha")) {
            return 1;
        }
    }

    if (!expect(saneScreencastFramerate(0.0) == 60,
                "A zero refresh rate did not use the 60 Hz fallback")
        || !expect(saneScreencastFramerate(std::numeric_limits<qreal>::quiet_NaN()) == 60,
                   "A NaN refresh rate did not use the 60 Hz fallback")
        || !expect(saneScreencastFramerate(144.0) == 144,
                   "A valid refresh rate was not preserved")
        || !expect(saneScreencastFramerate(1000.0) == 240,
                   "An excessive refresh rate was not clamped")
        || !expect(saneScreencastFramerate(-1.0) == 60,
                   "A negative refresh rate did not use the fallback")
        || !expect(saneScreencastFramerate(0.5) == 60,
                   "A sub-1 Hz refresh rate did not use the fallback")) {
        return 1;
    }

    return 0;
}

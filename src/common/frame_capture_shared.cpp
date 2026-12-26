//
// Copyright 2026 The ANGLE Project Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// frame_capture_shared.cpp:
//   Common code between the ANGLE frame-capture runtime and the replay trace fixture.
//

#include "common/frame_capture_shared.h"

#include "common/string_utils.h"

namespace angle
{
bool IsCaptureEnabledFromEnv()
{
    // Capture is opt-in so normal runs don't pay for capture bookkeeping.
    return IsTruthyString(
        GetEnvironmentVarOrUnCachedAndroidProperty(kEnabledVarName, kAndroidEnabled));
}

bool IsCaptureConfiguredFromEnv()
{
    if (!IsCaptureEnabledFromEnv())
    {
        return false;
    }
    // Capture runs if a start frame or a trigger is configured
    bool frameStartSet =
        !GetEnvironmentVarOrUnCachedAndroidProperty(kFrameStartVarName, kAndroidFrameStart).empty();
    bool triggerSet =
        !GetEnvironmentVarOrUnCachedAndroidProperty(kTriggerVarName, kAndroidTrigger).empty();
    return frameStartSet || triggerSet;
}
}  // namespace angle

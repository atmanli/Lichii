# Built-in Windows motion (developer preview)

WinMotion provides native Windows gyroscope and accelerometer input without
DSU or virtual controllers. Existing controller bindings remain unchanged.

This opt-in build integration uses the GPL-3.0-or-later WinMotion 0.1.0 source
preview from https://github.com/bigdoodah/WinMotion . The recovered driver
retains the Fritchii contributors' copyright notice. The source preview is
available at commit 647a43327ece2764a30e2e84bd625a277dc33a3d:
https://github.com/bigdoodah/WinMotion/blob/647a43327ece2764a30e2e84bd625a277dc33a3d/WinMotion-0.1.0-preview-source.zip

Extract the archive and configure a normal Windows x64 MSVC or clang-cl build
with `-DENABLE_WINDOWS_MOTION=ON` and
`-DWINMOTION_SOURCE_DIR=<absolute path to extracted source>`. The option is
off by default. Alternatively, use the installed WinMotion 0.1 CMake package.

Enable motion in Controls, keep the existing device for buttons and sticks,
right-click the motion binding, and choose Use built-in Windows motion once
both sensors have reported. Test the binding in a motion-enabled title and
check that existing SDL and DSU bindings still work. Verify sleep/wake.

Prior hardware validation: Lichii build 386 with the earlier integration
passed gameplay gyro aiming and one sleep/wake cycle on a 2024 ROG Ally X.
See https://github.com/Syyrhc/Lichii-Ally/pull/5#issuecomment-7202934007 .
This is not validation of the rebased branch.

The current port retains the existing Joy-Con 2 placement code and adapts
the per-handle six-axis changes from PR #5. The synthetic handle fixture
does not exercise Joy-Con 2 optical placement. Build and run it on Windows
with `python tools/allyx/Test-SixAxisHandles.py <output-directory>`.
The configuration-reset regression test verifies that an unavailable motion
sensor clears its stored sample without creating a mapping gesture. The
six-axis fixture checks rejection of unsupported raw Pokeball sampling handles
while the supported Fullkey Palma handle remains functional.
WinMotion intentionally retains gravity and zeros stale gyro velocity on quiet
reports; a missing fresh gyro report alone does not prove disconnection.
Physical sleep/wake recovery and controller compatibility on this exact revision
require hardware validation. The standalone WinMotion deterministic and
lifecycle tests passed on Linux; these do not exercise the native WinRT
sensor backend. No renderer changes are included.

Prepared with AI assistance.

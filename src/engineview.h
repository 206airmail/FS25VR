#pragma once

// Corrections to what the engine renders in VR, each behind its own expert key (fs25vr.ini, restart):
//  - aoProjectionFix: XeGTAO uses the real (off-centre) projection, for symmetricFrustum=0;
//  - depthOfField / lensFlare = 0: these effects are off while the headset runs.
// Two-phase install as InstallDisplayPlanes; a part whose code is not found stays as the engine has it.
void InstallEngineView(bool final);
// Every Present: whether the headset shows the game (read by the render threads, no lock).
void UpdateEngineView();
bool EngineViewVr();

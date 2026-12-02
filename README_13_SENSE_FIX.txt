FLY BRAIN BRIDGE — 13-SENSE MOD SOURCE FIX

WHY THE FLY WAS NOT JUMPING
The uploaded Python brain is the 13-sense version. The uploaded Geode source was
still the old 5-sense version. The Python server rejects old 5-value frames and
replies A 0 (NO JUMP). That matches the behaviour you described.

The uploaded fly_live state is already shaped for the 13-sense brain (62 parameters:
13 input gains + 48 readout weights + 1 bias). This fix changes the Geode mod protocol;
it does not require retraining or changing the saved state.

THE UPDATED MOD SENDS THESE 13 VALUES
1. spike looming
2. block looming
3. on ground
4. rising
5. falling
6. pad looming
7. orb looming
8. portal looming
9. slope looming
10. ball mode
11. flying mode (ship / UFO / wave)
12. gravity flipped
13. other mode (robot / spider / swing)

INSTALL / BUILD
1. Close Geometry Dash and both Python windows. Turn the Fly mod off first.
2. Back up your GitHub mod repository and your C:\fly folder.
3. In your GitHub mod repository, replace main.cpp with this package's main.cpp.
   Replace mod.json too (it labels the updated build v0.2.0).
4. Keep CMakeLists.txt, net.cpp, net.hpp, and .github/workflows/main.yml from your
   existing repository. The ZIP includes copies for reference, but you only need to
   replace main.cpp and mod.json in an existing matching project.
5. Commit the changes and open the Actions tab.
6. Wait for the build workflow to finish. Download the fly-brain-mod artifact.
7. Extract the artifact and copy the new .geode file into Geometry Dash's geode\mods
   folder, replacing the old Fly Brain Bridge mod. Make sure only one copy is present.
8. Restart Geometry Dash and confirm Fly Brain Bridge is enabled.

START THE PYTHON SIDE (same commands as before)
First Command Prompt:
  cd /d C:\fly
  python neural_map.py --world world.npz

Second Command Prompt:
  cd /d C:\fly
  python fly_dash.py live --world world.npz --state fly_live.npz --repeats 3 --visualize

KEEP THESE FILES
Do NOT replace world.npz, fly_live.npz, fly.npz, or fly_dash.py for this protocol fix.
Do NOT run upgrade.bat again. Your uploaded saved state already has 13-sense shape.

HOW TO CONFIRM
When Geometry Dash connects, the Python console should NOT show:
  "The mod sent 5 senses but this brain expects 13."
The new mod sends 13 feature values in every F frame. The cache log should also show
counts for hazards, solids, pads, orbs, portals, and slopes.

BUILD LIMITATION
This package is edited mod source, not a precompiled .geode file. This environment does
not have the Geode SDK/game build toolchain, so I could not compile it here or launch it
inside Geometry Dash. Let GitHub Actions compile it. If the build fails, do not install
anything; send the first red error block from the Actions log.

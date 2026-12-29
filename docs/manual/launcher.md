# Launcher

`PhasmaLauncher` is the window you start with. It does not render a scene. It writes `phasma_settings.json` next to the executable and then starts Editor, Player, or Animator.

![Phasma Launcher](images/launcher.png)

Open it from the build folder (`PhasmaLauncher.exe` on Windows, `PhasmaLauncher` on Linux). Esc or **Cancel** closes it without starting anything.

## Project

| Control | What it does |
|---|---|
| **Open Project** | Enter or browse to the folder containing `phasma_project.json`. |
| **New Project** | Choose an empty folder or enter a new path in **Destination**. The last folder name becomes the project name. |
| **Starter** | What the new project starts with; see [Starters](#starters). |
| **Create Project** | Writes the new project and selects it. Check the target next to **Launch**, then press **Launch** to start it. |

### Starters

**Empty Project** needs nothing else. The other starters are playable samples and need Python and the engine tools.

| Starter | What you get |
|---|---|
| **Empty Project** | A camera and a directional light. |
| **Top-Down Arena** | Angled orthographic camera, WASD movement, enemy waves, a pickup prefab and a HUD. |
| **Lit 3D Showcase** | A stepped plinth with directional and point lights, an orbit camera and a beacon you change with E. |
| **First-Person** | A courtyard with pillars. WASD to move, arrow keys or right-mouse drag to look, Space to jump, E for the switch and gate. |
| **Third-Person** | An arena with obstacles and a follow camera. WASD to move, Space to jump, gold goals to collect. |
| **Platformer** | Fixed and moving platforms, jumping, respawning and gold coins to collect. |
| **Physics Playground** | A stack of rigid-body crates. Space launches the ball, A/D aims, R resets the stack. |
| **2D Arcade** | An orthographic 2D view. WASD or arrow keys to move, targets to collect and patrolling bumpers to avoid. |

## Launch Options

Expand **Advanced: launch target, samples and graphics** to change the app, backend or display. The startup scene is on the main screen for targets that open a project.

| Control | What it does |
|---|---|
| **Run** | Which executable starts. **Phasma Editor** opens the project for editing. **Phasma Player** runs the startup scene. **Phasma Animator** opens the last `.pemesh` it had, or the model given with `--open`. |
| **Startup scene** | The `.pescene` loaded when Editor or Player starts. **Empty scene** starts without loading one. Disabled for Animator, which has no scenes. |
| **Open** (next to the scene) | Pick a `.pescene` from disk. |
| **Parameters** | Extra command-line arguments, appended after the launcher's own `--api` and `--display`. A later duplicate wins. Quote values that contain spaces. |

Arguments you can put in **Parameters**:

| Argument | Who reads it |
|---|---|
| `--api vulkan` or `--api dx12` | Editor, Player, Animator. Overrides the Backend radios. |
| `--display <index>` or `--screen <index>` | Which monitor the window opens on. |
| `--profiler` or `--profiler=<port>` | Player. Same idea as **Live profiler**, with an optional port. |
| `--profiler-port <port>` | Player. Port for the profiler stream. |
| `--open <model.pemesh>` | Animator. Opens that cooked mesh. |

## Rendering

| Control | What it does |
|---|---|
| **Backend** | Graphics API for the program you launch. **Vulkan** runs on Windows and Linux. **DX12** is Windows-only. The radios are locked when the API was already forced. |
| **Validation** | Turns on Vulkan validation layers, or the DX12 debug layer, GPU-based validation, and DRED. Use it to diagnose rendering and resource errors. It costs performance; leave it off when measuring frame time. |
| **Live profiler** | Player only. Passes `--profiler` and opens Phasma Profiler beside the game so it can stream timings. Leave it off unless you are profiling. |
| **GPU** | Which adapter class to request. **Auto** picks the best suitable adapter. **Integrated GPU**, **Discrete GPU**, and **CPU / Software** force a class for testing. If that class is missing, the engine falls back to Auto. |
| **Display** | Monitor for the launched app and the next launcher session. Start the launcher with `--display <index>` to override the saved choice. |
| **Present mode** | How frames are presented. **Default** keeps the scene or engine setting. **FIFO** is VSync without tearing. **Immediate** minimizes latency and can tear. **Mailbox** is low-latency VSync when the GPU supports it. **FIFO relaxed** can tear when a frame misses VSync. |

**Launch** checks the selection, saves `phasma_settings.json` if the inline settings editor was dirty, and starts the chosen program. **Cancel** closes the launcher.

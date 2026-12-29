#!/usr/bin/env python3
"""new_game.py — scaffold a self-contained PhasmaEngine mini-game project.

Emits, under <dir>/<Name>/:
  phasma_project.json          4-field descriptor (startup_scene = main.pescene)
  Assets/Scenes/main.pescene   topdown_arena template (scene_scripts.on_play wired)
  Assets/Scripts/<name>.lua     entry script (player + input + waves + HUD)
  Assets/Scripts/gamekit/*       pinned snapshot of the engine gamekit + json.lua
  Assets/Prefabs/*.peprefab      pinned snapshot of the prefab pack
  run_smoke.ps1                  writes phasma_settings.json + launches PhasmaPlayer

Projects are self-contained (gamekit/prefabs are COPIED, like the tracked binaries
in PhasmaProjects) so they keep working independent of the engine tree. Re-run with
--update-gamekit to refresh the copied gamekit/prefab snapshot in place.

Usage:
  python tools/new_game.py --name MyGame [--template topdown]
                           [--dir DIR]  (default: PhasmaProjects beside this engine checkout)
                           [--api vulkan] [--update-gamekit]
"""

import argparse
import json
import os
import re
import shutil
import sys

import minigamekit as mgk

DEFAULT_DIR = os.path.join(os.path.dirname(mgk.ENGINE_ROOT), "PhasmaProjects")
DEFAULT_PLAYER_EXE = os.path.join(mgk.ENGINE_ROOT, "build-ninja-full", "Release", "PhasmaPlayer.exe")

FLAG_PHYSICS = 4


# --- shared starter scene helpers ------------------------------------------


def make_material_factors(base_color, metallic=0.0, roughness=0.65, emissive=(0.0, 0.0, 0.0)):
    r, g, b = base_color
    er, eg, eb = emissive
    f0 = [
        r, g, b, 1.0,
        er, eg, eb, 0.0,
        metallic, roughness, 0.5, 1.0,
        0.0, 1.0, 0.0, 0.0,
    ]
    f1 = [
        0.0, 0.0, 1.5, 0.0,
        1.0, 1.0, 1.0, 0.0,
        0.0, 0.0, 0.0, 0.0,
        0.0, 0.0, 0.0, 0.0,
    ]
    return [f0, f1]


class StarterSceneBuilder:
    """Small builder for self-contained primitive starter scenes."""

    def __init__(self):
        self.sources = []
        self.meshes = []
        self.nodes = []

    def add_material_primitive(self, ptype, params, base_color, metallic=0.0, roughness=0.65, emissive=(0.0, 0.0, 0.0)):
        src_idx = len(self.sources)
        self.sources.append({"primitive_type": ptype, "primitive_params": list(params)})
        mesh_idx = len(self.meshes)
        self.meshes.append({
            "source": src_idx,
            "source_mesh": 0,
            "material_factors": make_material_factors(base_color, metallic, roughness, emissive),
        })
        return mesh_idx

    def add_camera(self, name, pos, euler, projection="perspective", fovx=1.25, ortho_size=14.0, speed=4.0):
        cam = {
            "projection": projection,
            "fovx": fovx,
            "near_plane": 0.1,
            "far_plane": 640.0,
            "speed": speed,
            "euler": list(euler),
        }
        if projection == "orthographic":
            cam["orthographic_size"] = ortho_size

        node_index = len(self.nodes)
        self.nodes.append({
            "name": name,
            "parent": -1,
            "local_matrix": mgk.mat_translate(*pos),
            "component_flags": mgk.FLAG_CAMERA,
            "camera": cam,
        })
        return node_index, cam, pos

    def add_sun(self, name="Sun", color=(1.0, 0.96, 0.88, 2.8)):
        self.nodes.append(mgk.light_node(name, color))

    def add_point_light(self, name, pos, color, radius=16.0):
        self.nodes.append({
            "name": name,
            "parent": -1,
            "local_matrix": mgk.mat_translate(*pos),
            "component_flags": mgk.FLAG_LIGHT,
            "light": {
                "type": "point",
                "color": list(color),
                "radius": radius,
            },
        })

    def add_mesh(self, name, mesh_idx, scale, pos, enabled=True, physics=None):
        node = mgk.mesh_node(name, mesh_idx, scale, pos, enabled=enabled)
        if physics is not None:
            node["component_flags"] = mgk.FLAG_MESH | FLAG_PHYSICS
            node["physics"] = physics
        self.nodes.append(node)

    def add_hud(self, status_text, hint_text):
        hud_index = len(self.nodes)
        self.nodes.append(mgk.group_node("HUD"))
        self.nodes.append(mgk.ui_text_node(
            "HUD_Status", hud_index, status_text, 32.0, 32.0, 760.0, 42.0,
            font_scale=2.2, text_color=(0.95, 0.97, 1.0, 1.0)))
        self.nodes.append(mgk.ui_text_node(
            "HUD_Hint", hud_index, hint_text, 32.0, 78.0, 960.0, 36.0,
            font_scale=1.6, text_color=(0.75, 0.84, 0.92, 0.95)))

    def build(self, cam_node_index, cam_def, cam_pos, on_play_script):
        cam_entry = {
            "name": self.nodes[cam_node_index]["name"],
            "position": list(cam_pos),
            "euler": list(cam_def["euler"]),
            "fovx": cam_def["fovx"],
            "projection": cam_def["projection"],
            "near_plane": cam_def["near_plane"],
            "far_plane": cam_def["far_plane"],
            "speed": cam_def["speed"],
            "node_index": cam_node_index,
        }
        if "orthographic_size" in cam_def:
            cam_entry["orthographic_size"] = cam_def["orthographic_size"]

        return {
            "settings": mgk.default_settings(),
            "sources": self.sources,
            "meshes": self.meshes,
            "nodes": self.nodes,
            "lights": [],
            "cameras": [cam_entry],
            "active_camera": 0,
            "scene_scripts": {"on_play": [on_play_script]},
        }


def build_lit3d_scene(on_play_script):
    b = StarterSceneBuilder()
    floor_m = b.add_material_primitive("cube", [1.0], (0.20, 0.23, 0.28), metallic=0.05, roughness=0.75)
    plinth_m = b.add_material_primitive("cube", [1.0], (0.48, 0.50, 0.54), metallic=0.10, roughness=0.55)
    pillar_m = b.add_material_primitive("cylinder", [0.45, 3.6], (0.36, 0.40, 0.46), metallic=0.20, roughness=0.45)
    beacon_m = b.add_material_primitive("sphere", [0.65], (0.20, 0.88, 1.0), metallic=0.15, roughness=0.20,
                                        emissive=(0.15, 0.70, 0.95))
    ring_m = b.add_material_primitive("torus", [1.15, 0.12], (0.95, 0.78, 0.30), metallic=0.85, roughness=0.25)

    cam_idx, cam_def, cam_pos = b.add_camera("Camera_0", (0.0, 5.2, 10.5), (0.36, 3.14159, 0.0))
    b.add_sun("Sun", (1.0, 0.95, 0.88, 2.4))
    b.add_point_light("BeaconLight", (0.0, 3.2, 0.0), (0.25, 0.85, 1.0, 14.0), radius=18.0)
    b.add_point_light("WarmFill", (-5.5, 4.2, 5.0), (1.0, 0.72, 0.45, 7.0), radius=16.0)

    b.add_mesh("Floor", floor_m, (26.0, 0.4, 26.0), (0.0, -0.2, 0.0))
    b.add_mesh("PlinthBase", plinth_m, (5.2, 0.6, 5.2), (0.0, 0.3, 0.0))
    b.add_mesh("PlinthTop", plinth_m, (3.0, 0.5, 3.0), (0.0, 0.85, 0.0))
    for i, (px, pz) in enumerate([(-4.5, -4.5), (4.5, -4.5), (-4.5, 4.5), (4.5, 4.5)], start=1):
        b.add_mesh("Pillar_%d" % i, pillar_m, (1.0, 1.0, 1.0), (px, 1.8, pz))

    b.add_mesh("Beacon", beacon_m, (1.0, 1.0, 1.0), (0.0, 2.4, 0.0))
    b.add_mesh("BeaconRing", ring_m, (1.0, 1.0, 1.0), (0.0, 2.4, 0.0))

    b.add_hud(
        "LIT 3D SHOWCASE | Beacon: Cyan | Orbit: ON",
        "A/D orbit | W/S zoom | Space toggle orbit | E cycle beacon light | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


def build_firstperson_scene(on_play_script):
    b = StarterSceneBuilder()
    floor_m = b.add_material_primitive("cube", [1.0], (0.34, 0.36, 0.38), metallic=0.0, roughness=0.82)
    wall_m = b.add_material_primitive("cube", [1.0], (0.55, 0.57, 0.60), metallic=0.05, roughness=0.70)
    pillar_m = b.add_material_primitive("cylinder", [0.5, 4.2], (0.42, 0.46, 0.52), metallic=0.15, roughness=0.55)
    gate_m = b.add_material_primitive("cube", [1.0], (0.18, 0.62, 0.58), metallic=0.35, roughness=0.35)
    switch_m = b.add_material_primitive("sphere", [0.32], (1.0, 0.65, 0.15), metallic=0.20, roughness=0.25,
                                        emissive=(0.9, 0.5, 0.1))

    cam_idx, cam_def, cam_pos = b.add_camera("Camera_0", (0.0, 1.7, 7.5), (0.0, 3.14159, 0.0))
    b.add_sun("Sun", (1.0, 0.96, 0.90, 2.5))
    b.add_point_light("SwitchLight", (2.6, 2.0, -3.2), (1.0, 0.65, 0.20, 10.0), radius=12.0)

    b.add_mesh("Floor", floor_m, (22.0, 0.4, 22.0), (0.0, -0.2, 0.0))
    b.add_mesh("Wall_N", wall_m, (22.0, 4.2, 0.6), (0.0, 2.1, -10.7))
    b.add_mesh("Wall_S", wall_m, (22.0, 4.2, 0.6), (0.0, 2.1, 10.7))
    b.add_mesh("Wall_W", wall_m, (0.6, 4.2, 22.0), (-10.7, 2.1, 0.0))
    b.add_mesh("Wall_E", wall_m, (0.6, 4.2, 22.0), (10.7, 2.1, 0.0))

    for i, (px, pz) in enumerate([(-5.0, -4.0), (5.0, -4.0), (-5.0, 3.5), (5.0, 3.5)], start=1):
        b.add_mesh("Pillar_%d" % i, pillar_m, (1.0, 1.0, 1.0), (px, 2.1, pz))

    b.add_mesh("Gate", gate_m, (4.4, 3.4, 0.45), (0.0, 1.7, -5.5))
    b.add_mesh("SwitchPedestal", wall_m, (0.7, 1.2, 0.7), (2.6, 0.6, -3.2))
    b.add_mesh("Switch", switch_m, (1.0, 1.0, 1.0), (2.6, 1.45, -3.2))

    b.add_hud(
        "FIRST-PERSON | Gate: CLOSED",
        "WASD move | Arrows or RMB drag look | Space jump | E toggle switch/gate | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


def build_thirdperson_scene(on_play_script):
    b = StarterSceneBuilder()
    floor_m = b.add_material_primitive("cube", [1.0], (0.24, 0.32, 0.26), metallic=0.0, roughness=0.80)
    obstacle_m = b.add_material_primitive("cube", [1.0], (0.52, 0.44, 0.36), metallic=0.05, roughness=0.68)
    player_m = b.add_material_primitive("cube", [1.0], (0.22, 0.58, 0.92), metallic=0.15, roughness=0.40)
    goal_m = b.add_material_primitive("sphere", [0.45], (1.0, 0.82, 0.20), metallic=0.40, roughness=0.22,
                                      emissive=(0.85, 0.62, 0.12))

    cam_idx, cam_def, cam_pos = b.add_camera("Camera_0", (0.0, 4.8, 9.5), (0.35, 3.14159, 0.0))
    b.add_sun("Sun", (1.0, 0.97, 0.90, 2.7))
    b.add_point_light("GoalLight", (0.0, 2.6, -6.0), (1.0, 0.82, 0.25, 10.0), radius=14.0)

    b.add_mesh("Floor", floor_m, (32.0, 0.4, 32.0), (0.0, -0.2, 0.0))
    b.add_mesh("Player", player_m, (0.9, 1.5, 0.9), (0.0, 0.75, 2.0))

    obstacles = [
        ("Obstacle_1", (2.4, 1.2, 2.4), (-5.5, 0.6, -2.5)),
        ("Obstacle_2", (2.4, 1.6, 2.4), (5.5, 0.8, -3.5)),
        ("Obstacle_3", (3.2, 1.0, 1.6), (-4.0, 0.5, 5.5)),
        ("Obstacle_4", (1.8, 2.0, 1.8), (6.0, 1.0, 4.5)),
    ]
    for name, scale, pos in obstacles:
        b.add_mesh(name, obstacle_m, scale, pos)

    goals = [
        (-6.0, 0.8, -7.5),
        (0.0, 0.8, -9.0),
        (6.5, 0.8, -7.0),
        (-8.0, 0.8, 1.5),
        (8.0, 0.8, 1.0),
    ]
    for i, pos in enumerate(goals, start=1):
        b.add_mesh("Goal_%d" % i, goal_m, (1.0, 1.0, 1.0), pos)

    b.add_hud(
        "THIRD-PERSON | Goals: 0 / 5",
        "WASD move | Space jump | Collect gold goals | R reset | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


def build_platformer_scene(on_play_script):
    b = StarterSceneBuilder()
    plat_m = b.add_material_primitive("cube", [1.0], (0.30, 0.38, 0.48), metallic=0.10, roughness=0.62)
    move_m = b.add_material_primitive("cube", [1.0], (0.24, 0.68, 0.60), metallic=0.20, roughness=0.45)
    player_m = b.add_material_primitive("cube", [1.0], (0.95, 0.36, 0.30), metallic=0.10, roughness=0.38)
    coin_m = b.add_material_primitive("torus", [0.35, 0.11], (1.0, 0.84, 0.18), metallic=0.80, roughness=0.22,
                                      emissive=(0.65, 0.48, 0.08))

    cam_idx, cam_def, cam_pos = b.add_camera("Camera_0", (0.0, 3.6, 14.5), (0.12, 3.14159, 0.0))
    b.add_sun("Sun", (1.0, 0.96, 0.88, 2.7))
    b.add_point_light("StageLight", (4.0, 6.0, 4.0), (0.75, 0.88, 1.0, 10.0), radius=24.0)

    b.add_mesh("StartPlatform", plat_m, (6.0, 0.8, 3.0), (-6.0, 0.0, 0.0))
    b.add_mesh("Platform_1", plat_m, (3.6, 0.7, 3.0), (0.0, 1.4, 0.0))
    b.add_mesh("MovingPlatform", move_m, (3.2, 0.6, 3.0), (5.5, 2.5, 0.0))
    b.add_mesh("Platform_2", plat_m, (4.2, 0.7, 3.0), (11.5, 3.6, 0.0))
    b.add_mesh("Platform_3", plat_m, (4.4, 0.7, 3.0), (17.5, 2.2, 0.0))

    b.add_mesh("Player", player_m, (0.9, 1.1, 0.9), (-6.0, 1.0, 0.0))

    coins = [
        (-4.0, 1.3, 0.0),
        (0.0, 2.6, 0.0),
        (5.5, 3.8, 0.0),
        (11.5, 4.9, 0.0),
        (17.5, 3.5, 0.0),
    ]
    for i, pos in enumerate(coins, start=1):
        b.add_mesh("Coin_%d" % i, coin_m, (1.0, 1.0, 1.0), pos)

    b.add_hud(
        "PLATFORMER | Coins: 0 / 5",
        "A/D or Arrows run | Space or W jump | R reset | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


def build_physics_scene(on_play_script):
    b = StarterSceneBuilder()
    floor_m = b.add_material_primitive("cube", [1.0], (0.24, 0.27, 0.32), metallic=0.05, roughness=0.78)
    backstop_m = b.add_material_primitive("cube", [1.0], (0.34, 0.38, 0.44), metallic=0.10, roughness=0.65)
    crate_m = b.add_material_primitive("cube", [1.0], (0.86, 0.50, 0.22), metallic=0.05, roughness=0.55)
    ball_m = b.add_material_primitive("sphere", [0.55], (0.20, 0.78, 0.96), metallic=0.65, roughness=0.22)

    cam_idx, cam_def, cam_pos = b.add_camera("Camera_0", (0.0, 4.5, 11.0), (0.28, 3.14159, 0.0))
    b.add_sun("Sun", (1.0, 0.96, 0.90, 2.8))
    b.add_point_light("ArenaLight", (0.0, 5.5, 1.0), (0.90, 0.95, 1.0, 10.0), radius=20.0)

    static_box = {
        "body_type": 0,
        "shape_type": 0,
        "mass": 0.0,
        "friction": 0.65,
        "restitution": 0.15,
        "auto_fit": True,
        "is_trigger": False,
        "layer": 0,
    }
    dynamic_box = {
        "body_type": 1,
        "shape_type": 0,
        "mass": 2.0,
        "friction": 0.60,
        "restitution": 0.20,
        "auto_fit": True,
        "is_trigger": False,
        "layer": 0,
    }
    dynamic_sphere = {
        "body_type": 1,
        "shape_type": 1,
        "mass": 6.0,
        "friction": 0.45,
        "restitution": 0.35,
        "auto_fit": True,
        "is_trigger": False,
        "layer": 0,
    }

    b.add_mesh("Floor", floor_m, (28.0, 0.6, 28.0), (0.0, -0.3, 0.0), physics=static_box)
    b.add_mesh("Backstop", backstop_m, (12.0, 4.0, 0.6), (0.0, 2.0, -6.5), physics=static_box)

    crates = [
        (-1.2, 0.55, -2.5),
        (0.0, 0.55, -2.5),
        (1.2, 0.55, -2.5),
        (-0.6, 1.60, -2.5),
        (0.6, 1.60, -2.5),
        (0.0, 2.65, -2.5),
    ]
    for i, pos in enumerate(crates, start=1):
        b.add_mesh("Crate_%d" % i, crate_m, (1.0, 1.0, 1.0), pos, physics=dynamic_box)

    b.add_mesh("LaunchBall", ball_m, (1.0, 1.0, 1.0), (0.0, 1.2, 5.5), physics=dynamic_sphere)

    b.add_hud(
        "PHYSICS PLAYGROUND | Launches: 0",
        "Space launch ball | A/D aim | R reset stack | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


def build_2d_scene(on_play_script):
    b = StarterSceneBuilder()
    board_m = b.add_material_primitive("cube", [1.0], (0.12, 0.15, 0.22), metallic=0.0, roughness=0.90)
    player_m = b.add_material_primitive("cube", [1.0], (0.20, 0.90, 0.85), metallic=0.10, roughness=0.30,
                                        emissive=(0.12, 0.55, 0.55))
    target_m = b.add_material_primitive("sphere", [0.45], (1.0, 0.82, 0.22), metallic=0.25, roughness=0.25,
                                        emissive=(0.80, 0.58, 0.10))
    hazard_m = b.add_material_primitive("cube", [1.0], (0.95, 0.28, 0.35), metallic=0.10, roughness=0.35,
                                        emissive=(0.55, 0.12, 0.18))

    cam_idx, cam_def, cam_pos = b.add_camera(
        "Camera_0", (0.0, 0.0, 18.0), (0.0, 3.14159, 0.0), projection="orthographic", ortho_size=8.5
    )
    b.add_sun("Sun", (1.0, 0.98, 0.95, 2.2))

    b.add_mesh("Board", board_m, (22.0, 13.0, 0.2), (0.0, 0.0, -0.6))
    b.add_mesh("Player", player_m, (0.95, 0.95, 0.25), (0.0, 0.0, 0.0))

    targets = [(-5.5, 3.0, 0.0), (5.5, 3.0, 0.0), (-5.5, -3.0, 0.0), (5.5, -3.0, 0.0), (0.0, 4.2, 0.0)]
    for i, pos in enumerate(targets, start=1):
        b.add_mesh("Target_%d" % i, target_m, (1.0, 1.0, 0.35), pos)

    b.add_mesh("Hazard_1", hazard_m, (1.1, 1.1, 0.25), (-3.0, 1.5, 0.0))
    b.add_mesh("Hazard_2", hazard_m, (1.1, 1.1, 0.25), (3.0, -1.5, 0.0))

    b.add_hud(
        "2D ARCADE | Score: 0",
        "WASD or Arrows move | Collect gold targets, avoid red bumpers | R reset | Edit " + on_play_script,
    )
    return b.build(cam_idx, cam_def, cam_pos, on_play_script)


# --- entry script templates ------------------------------------------------

ENTRY_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (MiniGameKit topdown template).
--
-- This is the scene's on_play entry script: it runs with PlayerOnly lifecycle when
-- the scene enters play (immediately, in the standalone player). It bootstraps the
-- gamekit and wires a minimal topdown loop: WASD player movement, an enemy wave
-- drawn from the authored pool, a follow camera, and the HUD. Edit freely.

-- Bootstrap gamekit (PhasmaEngine's Lua does not wire `require`; load it via fs).
local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

-- Smoke the scene.instantiate_prefab binding: drop one pickup near the start.
local pickup = scene.instantiate_prefab("Prefabs/pickup.peprefab")
if pickup and pickup.set_position then
    pickup:set_position(vec3(3.0, 0.4, 3.0))
    kit.log("spawned pickup prefab")
else
    kit.log("WARNING: pickup prefab did not instantiate")
end

-- Player ---------------------------------------------------------------------
local player_node = kit.scene.find("Player")
local player = kit.actor.wrap(player_node, {{ speed = 7.0, hp = 100 }})

kit.input.bind("move", {{ up = "W", down = "S", left = "A", right = "D" }})

-- Follow camera (orthographic, angled). Refines the authored Camera_0 each frame.
local cam = kit.camera.topdown(player_node, {{ height = 30.0, angle = 62.0, lerp = 8.0, size = 22.0 }})
kit.loop.add(function(dt) cam:update(dt) end, "post")

-- Enemy pool + waves ---------------------------------------------------------
local enemies = kit.pool.new("Enemy", 64)
local spawn_points = {{
    {{ x = -14.0, y = 0.5, z = -14.0 }}, {{ x = 14.0, y = 0.5, z = -14.0 }},
    {{ x = -14.0, y = 0.5, z = 14.0 }},  {{ x = 14.0, y = 0.5, z = 14.0 }},
    {{ x = 0.0,   y = 0.5, z = -16.0 }}, {{ x = 0.0,  y = 0.5, z = 16.0 }},
}}

local hud_wave = kit.scene.find("HUD_Wave")
local hud_hp = kit.scene.find("HUD_HP")
local wave_num = 0
local current_wave = nil
local next_wave_timer = nil
local player_spawn = player:position()

local function start_wave()
    wave_num = wave_num + 1
    current_wave = kit.wave.new({{ pool = enemies, points = spawn_points, count = 8, interval = 0.6 }})
    current_wave:on_clear(function()
        next_wave_timer = kit.timer.after(1.5, start_wave)
    end)
    current_wave:start()
    if hud_wave then kit.ui.text(hud_wave, "WAVE " .. wave_num) end
    kit.log("wave start wave=" .. wave_num)
end

kit.loop.add(function(dt)
    if current_wave then
        current_wave:update(dt)
    end
end, "main")

-- Enemies home in on the player; on contact they "hit" and recycle to the pool,
-- so a wave eventually clears and the next begins.
kit.loop.add(function(dt)
    local pp = player:position()
    enemies:each_active(function(node)
        local p = node:get_position()
        local dx, dz = pp.x - p.x, pp.z - p.z
        local dist = math.sqrt(dx * dx + dz * dz)
        if dist <= 1.2 then
            player:damage(6)
            enemies:release(node)
        else
            local step = 3.5 * dt
            node:set_position(vec3(p.x + dx / dist * step, p.y, p.z + dz / dist * step))
        end
    end)
end, "main")

-- Player control + HUD -------------------------------------------------------
kit.loop.add(function(dt)
    player:move_dir(kit.input.axis2("move"), dt)
    if hud_hp then kit.ui.bar(hud_hp, player:hp_fraction(), {{ label = "HP", width = 14, tint = true }}) end
    if player.dead then -- survive-forever smoke: respawn so the loop keeps running
        player.hp, player.dead = player.max_hp, false
    end
end, "main")

-- Agent actions use the same named input map as WASD and release after 12 frames.
local directions = {{
    left = {{ x = -1, y = 0 }},
    right = {{ x = 1, y = 0 }},
    up = {{ x = 0, y = -1 }},
    down = {{ x = 0, y = 1 }},
    wait = {{ x = 0, y = 0 }},
}}
local actions = {{
    {{ id = "left", description = "Move left for 12 frames." }},
    {{ id = "right", description = "Move right for 12 frames." }},
    {{ id = "up", description = "Move up for 12 frames." }},
    {{ id = "down", description = "Move down for 12 frames." }},
    {{ id = "wait", description = "Wait for 12 frames." }},
}}

local function public_state()
    local position = player:position()
    local visible_enemies = {{}}

    enemies:each_active(function(node)
        local p = node:get_position()
        visible_enemies[#visible_enemies + 1] = {{ id = node:get_name(), x = p.x, z = p.z }}
    end)
    table.sort(visible_enemies, function(a, b)
        return a.id < b.id
    end)

    local busy = kit.input.injected("move")

    return {{
        mode = "survival",
        terminal = false,
        score = wave_num - 1,
        busy = busy,
        observation = {{
            player = {{ x = position.x, z = position.z, hp = player.hp }},
            wave = wave_num,
            enemies = visible_enemies,
        }},
        actions = busy and {{}} or actions,
    }}
end

local game_driver = kit.driver.new({{
    id = "{name}",
    description = "Topdown survival. Move with bounded named inputs; observe until busy is false.",
    observe = public_state,
    -- Movement intent stays legal while positions change; HP/wave/enemy changes invalidate it.
    state_key = function(state)
        local ids = {{}}

        for _, enemy in ipairs(state.observation.enemies) do
            ids[#ids + 1] = enemy.id
        end

        return {{
            hp = state.observation.player.hp,
            wave = wave_num,
            enemies = ids,
            busy = state.busy,
        }}
    end,
    act = function(action_id)
        kit.input.inject("move", directions[action_id], 12)
    end,
    reset = function(seed)
        kit.input.clear_injected()
        kit.timer.cancel(next_wave_timer)
        next_wave_timer = nil

        enemies:release_all()
        table.sort(enemies.free, function(a, b)
            return a:get_name() < b:get_name()
        end)

        player.hp = player.max_hp
        player.dead = false
        player_node:set_position(vec3(player_spawn.x, player_spawn.y, player_spawn.z))

        wave_num = 0
        math.randomseed(seed)
        start_wave()
    end,
}})

start_wave()
kit.start()
hooks({{
    init = function()
        game_driver:attach()
        kit.loop.start()
    end,
    destroy = function()
        game_driver:detach()
        kit.input.clear_injected()
        kit.loop.stop()
    end,
}})
kit.log("{name} ready")
'''


# --- additional starter Lua scripts ----------------------------------------

LIT3D_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (Lit 3D Showcase starter).
-- Controls: A/D orbit | W/S zoom | Space toggle auto-orbit | E cycle beacon light.
-- Editing hint: select Beacon or BeaconLight in the Hierarchy, or edit this script.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local beacon = kit.scene.find("Beacon")
local ring = kit.scene.find("BeaconRing")
local hud_status = kit.scene.find("HUD_Status")
local cam = get_camera and get_camera() or nil

kit.input.bind("orbit", {{ left = "A", right = "D", up = "W", down = "S" }})
kit.input.bind("orbit_arrows", {{ left = "Left", right = "Right", up = "Up", down = "Down" }})
kit.input.bind("toggle_orbit", {{ keys = {{ "Space" }} }})
kit.input.bind("cycle_beacon", {{ keys = {{ "E" }} }})

local palette = {{
    {{ name = "Cyan",    color = vec3(0.25, 0.85, 1.0),  intensity = 14.0 }},
    {{ name = "Gold",    color = vec3(1.0,  0.76, 0.25), intensity = 16.0 }},
    {{ name = "Magenta", color = vec3(0.96, 0.30, 0.78), intensity = 15.0 }},
}}
local palette_idx = 1
local auto_orbit = true
local angle = 0.0
local radius = 10.5
local height = 5.2
local elapsed = 0.0

local function update_hud()
    if hud_status then
        local mode = auto_orbit and "ON" or "OFF"
        kit.ui.text(hud_status, "LIT 3D SHOWCASE | Beacon: " .. palette[palette_idx].name .. " | Orbit: " .. mode)
    end
end

kit.loop.add(function(dt)
    elapsed = elapsed + dt

    local move = kit.input.axis2("orbit")
    local arrows = kit.input.axis2("orbit_arrows")
    local turn = math.max(-1.0, math.min(1.0, move.x + arrows.x))
    local zoom = math.max(-1.0, math.min(1.0, move.y + arrows.y))

    if kit.input.pressed("toggle_orbit") then
        auto_orbit = not auto_orbit
        update_hud()
    end

    if kit.input.pressed("cycle_beacon") then
        palette_idx = (palette_idx % #palette) + 1
        update_hud()
    end

    if auto_orbit then
        angle = angle + 0.35 * dt
    end
    angle = angle + turn * 1.4 * dt
    radius = math.max(5.0, math.min(18.0, radius + zoom * 6.0 * dt))

    local bob = 2.4 + math.sin(elapsed * 2.2) * 0.22
    if beacon then
        beacon:set_position(vec3(0.0, bob, 0.0))
        beacon:set_rotation(vec3(0.0, elapsed * 45.0, 0.0))
    end
    if ring then
        ring:set_position(vec3(0.0, bob, 0.0))
        ring:set_rotation(vec3(elapsed * 35.0, elapsed * 60.0, 0.0))
    end

    if lights and lights.set_point_light then
        local entry = palette[palette_idx]
        local pulse = entry.intensity * (0.85 + 0.25 * math.sin(elapsed * 3.5))
        lights.set_point_light(0, vec3(0.0, bob + 0.8, 0.0), entry.color, pulse, 18.0)
    end

    if cam then
        local cx = math.sin(angle) * radius
        local cz = math.cos(angle) * radius
        cam:set_position(vec3(cx, height, cz))
        cam:look_at(vec3(0.0, 1.8, 0.0))
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (Lit 3D Showcase — edit Assets/Scripts/{name}.lua)")
'''

FIRSTPERSON_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (First-Person starter).
-- Controls: WASD move | Left/Right arrows or RMB drag look | Space jump | E toggle switch/gate.
-- Editing hint: edit this script or move Gate/Switch/Pillars in the Hierarchy.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local gate = kit.scene.find("Gate")
local hud_status = kit.scene.find("HUD_Status")
local cam = get_camera and get_camera() or nil

kit.input.bind("move", {{ up = "W", down = "S", left = "A", right = "D" }})
kit.input.bind("turn", {{ left = "Left", right = "Right", up = "Up", down = "Down" }})
kit.input.bind("jump", {{ keys = {{ "Space" }} }})
kit.input.bind("interact", {{ keys = {{ "E" }} }})

local pos = vec3(0.0, 1.7, 7.5)
local yaw = math.pi
local pitch = 0.0
local vel_y = 0.0
local eye_height = 1.7
local gate_open = false
local gate_y = 1.7

local function update_hud()
    if hud_status then
        local state = gate_open and "OPEN" or "CLOSED"
        kit.ui.text(hud_status, "FIRST-PERSON | Gate: " .. state)
    end
end

kit.loop.add(function(dt)
    local turn = kit.input.axis2("turn")
    yaw = yaw - turn.x * 2.1 * dt
    pitch = math.max(-1.1, math.min(1.1, pitch + turn.y * 1.4 * dt))

    if input and input.is_right_mouse_down and input.is_right_mouse_down() and input.get_mouse_delta then
        local md = input.get_mouse_delta()
        yaw = yaw - (md.x or 0.0) * 0.0045
        pitch = math.max(-1.1, math.min(1.1, pitch + (md.y or 0.0) * 0.0045))
    elseif input and input.get_mouse_delta then
        input.get_mouse_delta()
    end

    local move = kit.input.axis2("move")
    local fwd_x, fwd_z = math.sin(yaw), math.cos(yaw)
    local right_x, right_z = -fwd_z, fwd_x
    local speed = 6.5

    local dx = (-move.y * fwd_x + move.x * right_x) * speed * dt
    local dz = (-move.y * fwd_z + move.x * right_z) * speed * dt

    pos.x = math.max(-9.5, math.min(9.5, pos.x + dx))
    pos.z = math.max(-9.5, math.min(9.5, pos.z + dz))

    if pos.y <= eye_height + 0.01 and kit.input.pressed("jump") then
        vel_y = 7.2
    end
    vel_y = vel_y - 20.0 * dt
    pos.y = pos.y + vel_y * dt
    if pos.y < eye_height then
        pos.y = eye_height
        vel_y = 0.0
    end

    if kit.input.pressed("interact") then
        gate_open = not gate_open
        update_hud()
        if lights and lights.set_point_light then
            local col = gate_open and vec3(0.25, 1.0, 0.45) or vec3(1.0, 0.65, 0.20)
            lights.set_point_light(0, vec3(2.6, 2.0, -3.2), col, 12.0, 12.0)
        end
    end

    local target_y = gate_open and 4.8 or 1.7
    gate_y = gate_y + (target_y - gate_y) * math.min(1.0, 6.0 * dt)
    if gate then
        gate:set_position(vec3(0.0, gate_y, -5.5))
    end

    if cam then
        cam:set_position(pos)
        cam:set_euler(vec3(pitch, yaw, 0.0))
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (First-Person — edit Assets/Scripts/{name}.lua)")
'''

THIRDPERSON_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (Third-Person starter).
-- Controls: WASD move | Space jump | R reset goals.
-- Editing hint: adjust follow distance/speed or add Goal nodes in the Hierarchy.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local player = kit.scene.find("Player")
local hud_status = kit.scene.find("HUD_Status")
local cam = get_camera and get_camera() or nil

local goals = {{}}
for i = 1, 5 do
    local node = kit.scene.find("Goal_" .. i)
    if node then
        goals[#goals + 1] = {{ node = node, pos = node:get_position(), collected = false }}
    end
end

kit.input.bind("move", {{ up = "W", down = "S", left = "A", right = "D" }})
kit.input.bind("jump", {{ keys = {{ "Space" }} }})
kit.input.bind("reset", {{ keys = {{ "R" }} }})

local atan2 = math.atan2 or math.atan
local pos = vec3(0.0, 0.75, 2.0)
local vel_y = 0.0
local ground_y = 0.75
local facing_deg = 0.0
local score = 0
local cam_pos = vec3(0.0, 4.8, 9.5)
local elapsed = 0.0

local function update_hud()
    if hud_status then
        if score >= #goals and #goals > 0 then
            kit.ui.text(hud_status, "THIRD-PERSON | All " .. #goals .. " goals collected! Press R to replay")
        else
            kit.ui.text(hud_status, "THIRD-PERSON | Goals: " .. score .. " / " .. #goals)
        end
    end
end

local function reset_run()
    pos = vec3(0.0, ground_y, 2.0)
    vel_y = 0.0
    score = 0
    for _, g in ipairs(goals) do
        g.collected = false
        g.node:set_enabled(true)
    end
    update_hud()
end

kit.loop.add(function(dt)
    elapsed = elapsed + dt

    if kit.input.pressed("reset") then
        reset_run()
    end

    local move = kit.input.axis2("move")
    local len = math.sqrt(move.x * move.x + move.y * move.y)
    if len > 0.01 then
        local nx, nz = move.x / len, move.y / len
        pos.x = math.max(-14.5, math.min(14.5, pos.x + nx * 7.5 * dt))
        pos.z = math.max(-14.5, math.min(14.5, pos.z + nz * 7.5 * dt))
        facing_deg = math.deg(atan2(nx, nz))
    end

    if pos.y <= ground_y + 0.01 and kit.input.pressed("jump") then
        vel_y = 8.2
    end
    vel_y = vel_y - 22.0 * dt
    pos.y = pos.y + vel_y * dt
    if pos.y < ground_y then
        pos.y = ground_y
        vel_y = 0.0
    end

    if player then
        player:set_position(pos)
        player:set_rotation(vec3(0.0, facing_deg, 0.0))
    end

    for i, g in ipairs(goals) do
        if not g.collected then
            local bob = g.pos.y + math.sin(elapsed * 3.0 + i) * 0.2
            g.node:set_position(vec3(g.pos.x, bob, g.pos.z))
            local dx, dz = pos.x - g.pos.x, pos.z - g.pos.z
            if dx * dx + dz * dz < 1.35 * 1.35 and math.abs(pos.y - bob) < 1.5 then
                g.collected = true
                g.node:set_enabled(false)
                score = score + 1
                update_hud()
            end
        end
    end

    if cam then
        local desired = vec3(pos.x, pos.y + 4.2, pos.z + 7.5)
        local alpha = 1.0 - math.exp(-7.0 * dt)
        cam_pos = vec3(
            cam_pos.x + (desired.x - cam_pos.x) * alpha,
            cam_pos.y + (desired.y - cam_pos.y) * alpha,
            cam_pos.z + (desired.z - cam_pos.z) * alpha
        )
        cam:set_position(cam_pos)
        cam:look_at(vec3(pos.x, pos.y + 0.6, pos.z))
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (Third-Person — edit Assets/Scripts/{name}.lua)")
'''

PLATFORMER_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (Platformer starter).
-- Controls: A/D or Left/Right run | Space or W jump | R reset.
-- Editing hint: edit platform bounds or add Coin nodes in main.pescene & this script.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local player = kit.scene.find("Player")
local moving_node = kit.scene.find("MovingPlatform")
local hud_status = kit.scene.find("HUD_Status")
local cam = get_camera and get_camera() or nil

local platforms = {{
    {{ x = -6.0, y = 0.0, hw = 3.0, hh = 0.40 }},
    {{ x =  0.0, y = 1.4, hw = 1.8, hh = 0.35 }},
    {{ x =  5.5, y = 2.5, hw = 1.6, hh = 0.30, moving = true, base_x = 5.5, amp = 1.8 }},
    {{ x = 11.5, y = 3.6, hw = 2.1, hh = 0.35 }},
    {{ x = 17.5, y = 2.2, hw = 2.2, hh = 0.35 }},
}}

local coins = {{}}
for i = 1, 5 do
    local node = kit.scene.find("Coin_" .. i)
    if node then
        coins[#coins + 1] = {{ node = node, pos = node:get_position(), collected = false }}
    end
end

kit.input.bind("move", {{ left = "A", right = "D", up = "W", down = "S" }})
kit.input.bind("move_arrows", {{ left = "Left", right = "Right", up = "Up", down = "Down" }})
kit.input.bind("jump", {{ keys = {{ "Space", "W", "Up" }} }})
kit.input.bind("reset", {{ keys = {{ "R" }} }})

local px, py = -6.0, 1.0
local vx, vy = 0.0, 0.0
local grounded = false
local score = 0
local elapsed = 0.0
local cam_x, cam_y = -4.0, 3.4
local half_w, half_h = 0.45, 0.55

local function update_hud()
    if hud_status then
        if score >= #coins and #coins > 0 then
            kit.ui.text(hud_status, "PLATFORMER | All " .. #coins .. " coins collected! Press R to replay")
        else
            kit.ui.text(hud_status, "PLATFORMER | Coins: " .. score .. " / " .. #coins)
        end
    end
end

local function respawn(reset_coins)
    px, py = -6.0, 1.2
    vx, vy = 0.0, 0.0
    grounded = false
    if reset_coins then
        score = 0
        for _, c in ipairs(coins) do
            c.collected = false
            c.node:set_enabled(true)
        end
        update_hud()
    end
end

kit.loop.add(function(dt)
    elapsed = elapsed + dt

    if kit.input.pressed("reset") then
        respawn(true)
    end

    local move_dx = 0.0
    for _, plat in ipairs(platforms) do
        if plat.moving then
            local prev_x = plat.x
            plat.x = plat.base_x + math.sin(elapsed * 1.6) * plat.amp
            move_dx = plat.x - prev_x
            if moving_node then
                moving_node:set_position(vec3(plat.x, plat.y, 0.0))
            end
        end
    end

    local m1 = kit.input.axis2("move")
    local m2 = kit.input.axis2("move_arrows")
    local dir = math.max(-1.0, math.min(1.0, m1.x + m2.x))
    vx = dir * 6.8

    if grounded and kit.input.pressed("jump") then
        vy = 9.6
        grounded = false
    end

    local prev_bottom = py - half_h
    vy = vy - 24.0 * dt
    px = px + vx * dt
    py = py + vy * dt
    grounded = false

    for _, plat in ipairs(platforms) do
        local top = plat.y + plat.hh
        local within_x = (px + half_w > plat.x - plat.hw) and (px - half_w < plat.x + plat.hw)
        if within_x and vy <= 0.0 and prev_bottom >= top - 0.15 and (py - half_h) <= top then
            py = top + half_h
            vy = 0.0
            grounded = true
            if plat.moving then
                px = px + move_dx
            end
            break
        end
    end

    if py < -6.0 then
        respawn(false)
    end

    if player then
        player:set_position(vec3(px, py, 0.0))
    end

    for _, c in ipairs(coins) do
        if not c.collected then
            c.node:set_rotation(vec3(0.0, elapsed * 140.0, 0.0))
            local dx = px - c.pos.x
            local dy = py - c.pos.y
            if dx * dx + dy * dy < 0.95 * 0.95 then
                c.collected = true
                c.node:set_enabled(false)
                score = score + 1
                update_hud()
            end
        end
    end

    if cam then
        local a = 1.0 - math.exp(-6.0 * dt)
        cam_x = cam_x + (px + 1.5 - cam_x) * a
        cam_y = cam_y + (math.max(2.5, py + 1.8) - cam_y) * a
        cam:set_position(vec3(cam_x, cam_y, 14.0))
        cam:look_at(vec3(cam_x, cam_y - 0.8, 0.0))
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (Platformer — edit Assets/Scripts/{name}.lua)")
'''

PHYSICS_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (Physics Playground starter).
-- Controls: Space launch ball | A/D aim | R reset crate stack.
-- Editing hint: tweak crate mass/restitution in the Inspector or launch speed below.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local ball = kit.scene.find("LaunchBall")
local hud_status = kit.scene.find("HUD_Status")

local crates = {{}}
for i = 1, 6 do
    local node = kit.scene.find("Crate_" .. i)
    if node then
        crates[#crates + 1] = {{ node = node, start = node:get_position() }}
    end
end

kit.input.bind("aim", {{ left = "A", right = "D", up = "W", down = "S" }})
kit.input.bind("launch", {{ keys = {{ "Space" }} }})
kit.input.bind("reset", {{ keys = {{ "R" }} }})

local aim_x = 0.0
local launches = 0

local function update_hud()
    if hud_status then
        kit.ui.text(hud_status, string.format("PHYSICS PLAYGROUND | Launches: %d | Aim X: %.1f", launches, aim_x))
    end
end

-- node:set_position alone does not move a simulated body; physics.set_transform moves both and stops the body.
local function place_body(node, x, y, z)
    if physics and physics.has_body(node) then
        physics.set_transform(node, x, y, z, 0.0, 0.0, 0.0, 1.0)
    end
end

local function reset_stack()
    for _, c in ipairs(crates) do
        place_body(c.node, c.start.x, c.start.y, c.start.z)
    end
    if ball then
        place_body(ball, aim_x, 1.2, 5.5)
    end
    update_hud()
end

local function launch_ball()
    if not ball then return end
    place_body(ball, aim_x, 1.35, 5.5)
    if physics and physics.has_body(ball) then
        physics.set_velocity(ball, -aim_x * 0.4, 2.2, -16.5)
    end
    launches = launches + 1
    update_hud()
end

kit.loop.add(function(dt)
    local aim = kit.input.axis2("aim")
    if math.abs(aim.x) > 0.01 then
        aim_x = math.max(-3.0, math.min(3.0, aim_x + aim.x * 3.5 * dt))
        update_hud()
    end

    if kit.input.pressed("launch") then
        launch_ball()
    end

    if kit.input.pressed("reset") then
        reset_stack()
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (Physics Playground — edit Assets/Scripts/{name}.lua)")
'''

ARCADE_2D_TEMPLATE = r'''-- {Name} — generated by tools/new_game.py (2D Arcade starter).
-- Controls: WASD or Arrow keys move | Collect gold targets, avoid red bumpers | R reset.
-- Editing hint: adjust ortho_size on Camera_0 or add Sprite/Target nodes in the Hierarchy.

local kit = (function()
    local path = "Scripts/gamekit/init.lua"
    local src = fs.read(path)
    if not src then error("[{name}] gamekit not found at " .. path) end
    return load(src, "@" .. path, "bt", _ENV)()
end)()

local player = kit.scene.find("Player")
local hazard_1 = kit.scene.find("Hazard_1")
local hazard_2 = kit.scene.find("Hazard_2")
local hud_status = kit.scene.find("HUD_Status")

local targets = {{}}
for i = 1, 5 do
    local node = kit.scene.find("Target_" .. i)
    if node then
        targets[#targets + 1] = node
    end
end

kit.input.bind("move", {{ up = "W", down = "S", left = "A", right = "D" }})
kit.input.bind("move_arrows", {{ up = "Up", down = "Down", left = "Left", right = "Right" }})
kit.input.bind("reset", {{ keys = {{ "R" }} }})

local px, py = 0.0, 0.0
local score = 0
local elapsed = 0.0

local function update_hud()
    if hud_status then
        kit.ui.text(hud_status, "2D ARCADE | Score: " .. score)
    end
end

local function relocate_target(node, seed)
    local rx = ((seed * 37 % 15) - 7) * 1.15
    local ry = ((seed * 53 % 9) - 4) * 1.10
    node:set_position(vec3(rx, ry, 0.0))
end

kit.loop.add(function(dt)
    elapsed = elapsed + dt

    if kit.input.pressed("reset") then
        px, py = 0.0, 0.0
        score = 0
        update_hud()
    end

    local m1 = kit.input.axis2("move")
    local m2 = kit.input.axis2("move_arrows")
    local mx = math.max(-1.0, math.min(1.0, m1.x + m2.x))
    local my = math.max(-1.0, math.min(1.0, -(m1.y + m2.y)))
    local len = math.sqrt(mx * mx + my * my)
    if len > 1.0 then
        mx, my = mx / len, my / len
    end

    px = math.max(-9.8, math.min(9.8, px + mx * 8.5 * dt))
    py = math.max(-5.5, math.min(5.5, py + my * 8.5 * dt))
    if player then
        player:set_position(vec3(px, py, 0.0))
    end

    local h1x, h1y = math.sin(elapsed * 1.8) * 6.0, 1.8
    local h2x, h2y = -math.sin(elapsed * 2.1) * 6.0, -1.8
    if hazard_1 then hazard_1:set_position(vec3(h1x, h1y, 0.0)) end
    if hazard_2 then hazard_2:set_position(vec3(h2x, h2y, 0.0)) end

    if (px - h1x) ^ 2 + (py - h1y) ^ 2 < 1.0 or (px - h2x) ^ 2 + (py - h2y) ^ 2 < 1.0 then
        px, py = 0.0, 0.0
    end

    for i, node in ipairs(targets) do
        local tp = node:get_position()
        local dx, dy = px - tp.x, py - tp.y
        if dx * dx + dy * dy < 1.05 * 1.05 then
            score = score + 1
            relocate_target(node, score + i * 7)
            update_hud()
        end
    end
end, "main")

update_hud()
kit.start()
hooks({{
    init = function() kit.loop.start() end,
    destroy = function() kit.loop.stop() end,
}})
kit.log("{name} ready (2D Arcade — edit Assets/Scripts/{name}.lua)")
'''

TEMPLATES = {
    "topdown": (mgk.build_topdown_scene, ENTRY_TEMPLATE),
    "lit3d": (build_lit3d_scene, LIT3D_TEMPLATE),
    "firstperson": (build_firstperson_scene, FIRSTPERSON_TEMPLATE),
    "thirdperson": (build_thirdperson_scene, THIRDPERSON_TEMPLATE),
    "platformer": (build_platformer_scene, PLATFORMER_TEMPLATE),
    "physics": (build_physics_scene, PHYSICS_TEMPLATE),
    "2d": (build_2d_scene, ARCADE_2D_TEMPLATE),
}


# --- run_smoke.ps1 template -------------------------------------------------

SMOKE_TEMPLATE = r'''# run_smoke.ps1 — launch {Name} in PhasmaPlayer and assert it loads cleanly.
# Generated by tools/new_game.py. Writes phasma_settings.json next to the player
# exe (that is where ResolveProjectSelection looks), force-exits any stale player,
# launches with the configured graphics API, waits, then checks the engine log.
$ErrorActionPreference = "Stop"

$exe       = {exe_expr}
$project   = $PSScriptRoot
$api       = "{api}"
$startup   = "Assets/Scenes/main.pescene"

if (-not (Test-Path $exe)) {{ Write-Host "SMOKE FAIL: player exe not found: $exe"; exit 3 }}
$exeDir = Split-Path $exe
$settings = Join-Path $exeDir "phasma_settings.json"
$log = Join-Path $exeDir "PhasmaEngine.log"

# Point the player at this project without clobbering other launcher settings.
$settingsObj = [ordered]@{{}}
if (Test-Path $settings) {{
    try {{
        $existing = Get-Content $settings -Raw | ConvertFrom-Json
        if ($null -ne $existing) {{
            foreach ($prop in $existing.PSObject.Properties) {{
                $settingsObj[$prop.Name] = $prop.Value
            }}
        }}
    }} catch {{
        Write-Host "SMOKE WARN: could not parse existing $settings; writing fresh settings."
    }}
}}
$settingsObj["project_path"] = $project
$settingsObj["startup_scene"] = $startup
$settingsObj | ConvertTo-Json -Depth 10 | Set-Content -Encoding UTF8 $settings

# Force-exit any stale player and clear the old log so our run is unambiguous.
Get-Process PhasmaPlayer -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500
if (Test-Path $log) {{ Remove-Item -Force $log -ErrorAction SilentlyContinue }}

Write-Host "Launching $exe --api $api ..."
$proc = Start-Process $exe -ArgumentList '--api', $api, '--display', '0' -WorkingDirectory $exeDir -PassThru
Start-Sleep -Seconds 18

$alive = -not $proc.HasExited
if (-not $alive) {{ Write-Host ("SMOKE: player EXITED early code=0x{{0:X8}}" -f $proc.ExitCode) }}
else {{ Write-Host "SMOKE: player ALIVE after 18s (pid=$($proc.Id))" }}

$logText = ""
if (Test-Path $log) {{ $logText = Get-Content $log -Raw }}

$sceneLoaded = $logText -match "Scene loaded from:"
{extra_checks}$luaErr      = ($logText -split "`n" | Where-Object {{ $_ -match "\[Lua\].*error" }})

Write-Host "scene loaded:        $sceneLoaded"
{extra_prints}if ($luaErr) {{ Write-Host "LUA ERRORS:"; $luaErr | ForEach-Object {{ Write-Host "  $_" }} }}

Write-Host "----- tail of PhasmaEngine.log -----"
if ($logText) {{ ($logText -split "`n" | Select-Object -Last 25) | ForEach-Object {{ Write-Host $_ }} }}

# Leave the player running so a human can drive WASD; pass -Stop to kill it.
if ($args -contains '-Stop' -and $alive) {{ Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue }}

if ($alive -and $sceneLoaded -and -not $luaErr) {{ Write-Host "SMOKE PASS"; exit 0 }}
Write-Host "SMOKE FAIL"; exit 1
'''


def ps_single_quote(value):
    return "'" + value.replace("'", "''") + "'"


def sanitize_name(name):
    slug = re.sub(r"[^0-9a-zA-Z]+", "", name).lower()
    if not slug and not any(ch.isalnum() for ch in name):
        raise SystemExit("error: --name must contain alphanumeric characters")
    return slug or "game"  # a name with no ASCII letters or digits still needs an ASCII script file name


def copy_gamekit(project_dir):
    dst = os.path.join(project_dir, "Assets", "Scripts", "gamekit")
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(mgk.GAMEKIT_SRC, dst)


def copy_prefabs(project_dir):
    dst = os.path.join(project_dir, "Assets", "Prefabs")
    os.makedirs(dst, exist_ok=True)
    for name in os.listdir(mgk.PREFABS_SRC):
        if name.endswith(".peprefab"):
            shutil.copyfile(os.path.join(mgk.PREFABS_SRC, name), os.path.join(dst, name))


def write_text(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def main():
    parser = argparse.ArgumentParser(description="Scaffold a PhasmaEngine mini-game")
    parser.add_argument("--name", required=True, help="project name (e.g. MyGame)")
    parser.add_argument("--template", default="topdown", choices=list(TEMPLATES.keys()),
                        help="playable starter template")
    parser.add_argument("--dir", default=DEFAULT_DIR, help="parent directory for the project")
    parser.add_argument("--api", default="vulkan", choices=["vulkan", "dx12"],
                        help="graphics API the smoke runner launches with")
    parser.add_argument("--player-exe", default=DEFAULT_PLAYER_EXE,
                        help="path to PhasmaPlayer.exe for run_smoke.ps1")
    parser.add_argument("--update-gamekit", action="store_true",
                        help="only refresh the copied gamekit + prefab snapshot, then exit")
    args = parser.parse_args()

    name = args.name
    slug = sanitize_name(name)
    project_dir = os.path.join(args.dir, name)

    if args.update_gamekit:
        if not os.path.isdir(project_dir):
            raise SystemExit("error: project does not exist: " + project_dir)
        copy_gamekit(project_dir)
        copy_prefabs(project_dir)
        print("refreshed gamekit + prefabs in", project_dir)
        return

    if os.path.exists(os.path.join(project_dir, "phasma_project.json")):
        raise SystemExit("error: a project named '%s' already exists at %s" % (name, project_dir))

    os.makedirs(project_dir, exist_ok=True)

    # 1. project descriptor (exactly the 4 fields ProjectConfig parses)
    write_text(os.path.join(project_dir, "phasma_project.json"),
               json.dumps({
                   "version": 1,
                   "name": name,
                   "assets": "Assets",
                   "startup_scene": "Assets/Scenes/main.pescene",
               }, indent=4) + "\n")

    # 2. startup scene from the selected starter template, wired to the entry script
    on_play = "Assets/Scripts/%s.lua" % slug
    scene_builder, script_template = TEMPLATES[args.template]
    scene = scene_builder(on_play)
    write_text(os.path.join(project_dir, "Assets", "Scenes", "main.pescene"),
               json.dumps(scene, indent=4) + "\n")

    # 3. entry script
    write_text(os.path.join(project_dir, "Assets", "Scripts", "%s.lua" % slug),
               script_template.format(Name=name, name=slug))

    # 4. gamekit + 5. prefab pack (pinned snapshots)
    copy_gamekit(project_dir)
    copy_prefabs(project_dir)

    # 6. smoke runner, which finds the player relative to itself so it holds no machine-specific path
    try:
        rel_exe = os.path.relpath(args.player_exe, project_dir)
        player_exe_expr = "Join-Path $PSScriptRoot " + ps_single_quote(rel_exe)
    except ValueError:  # the player is on another drive
        player_exe_expr = ps_single_quote(args.player_exe)

    if args.template == "topdown":
        extra_checks = (
            '$prefabOk    = $logText -match "Prefab instantiated from:"\n'
            '$waveOk      = $logText -match "wave start wave="\n'
        )
        extra_prints = (
            'Write-Host "prefab instantiated: $prefabOk"\n'
            'Write-Host "wave started:        $waveOk"\n'
        )
    else:
        extra_checks = ""
        extra_prints = ""

    write_text(os.path.join(project_dir, "run_smoke.ps1"),
               SMOKE_TEMPLATE.format(
                   Name=name,
                   exe_expr=player_exe_expr,
                   api=args.api,
                   extra_checks=extra_checks,
                   extra_prints=extra_prints,
               ))

    if sys.stdout:
        sys.stdout.reconfigure(errors="backslashreplace")  # a redirected stdout may not hold the project's name
    print("created project:", project_dir)
    print("  startup scene: Assets/Scenes/main.pescene")
    print("  entry script:  %s" % on_play)
    print("  smoke:         powershell -ExecutionPolicy Bypass -File \"%s\""
          % os.path.join(project_dir, "run_smoke.ps1"))


if __name__ == "__main__":
    main()

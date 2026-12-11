# PhasmaEngine Rendering, RHI & C++ Interactive Handbook

A self-contained, source-verified **Learn First → Quiz Second** interactive handbook grounded directly in PhasmaEngine’s live Vulkan, DirectX 12, and WebGPU code.

## Quick Start
Open `index.html` (`docs/rendering-refresher/index.html`) directly in any browser (works over `file://`, zero server needed).

## Structure (Learn → Simulate → Run Live → Quiz)
1. **7 Multi-Page Study Chapters (`lessons/l1-rhi-cpp.js` … `lessons/l7-pe-pipeline.js`)**:
   - Every chapter opens into **2–3 illustrated study pages** explaining *why* each rendering, RHI, C++, and Vulkan/DX12/WebGPU feature exists, with side-by-side cross-API tables, pseudocode, annotated real PE C++/HLSL excerpts, clickable `vscode://` jump links, and AI-code red flags.
2. **7 Custom Hardware & Artifact PNG Illustrations (`assets/`)** — zero UML diagrams.
3. **5 Interactive Visual Simulators (`visuals.js`)** — Frame-in-Flight & Semaphore Swimlane, Memory & ReBAR Highway, Pipeline Barrier Hazard Sandbox, Cross-API Binding / Root Signature X-Ray, and PE `SceneRenderGraph` Pass Strip.
4. **10 Live Runnable PE Labs (`pe-labs/` + `rhi-fault-lab/`)**:
   - **4 OK vs. FAULT PE Scene Pairs** launched via `python docs/rendering-refresher/pe-labs/run_scene_lab.py <scene> --api vulkan|dx12`.
   - **6 Isolated Opt-In C++ RHI Fault Labs** (`-DPE_BUILD_RHI_REFRESHER_LAB=ON`, default `OFF`) runnable via `PhasmaRhiRefresherLab.exe --api vulkan|dx12 --lab <name|all> --mode ok|fault`.
5. **108 Post-Chapter Mastery Questions (`modules/m1-rhi-cpp.js` … `modules/m7-pe-pipeline.js`)** — unlocked right after each chapter’s guide (plus AI-Code Audit Drill & Timed Exam Mode).

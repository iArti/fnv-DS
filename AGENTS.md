# fnv-DS development notes

- Target: Anbernic RG DS (RK3568/Cortex-A55, Mali-G52), 64-bit ROCKNIX.
- Keep the native ARM64 recompilation and SDL2/GLES runtime. Build on an x86-64 Linux/WSL PC.
- The first milestone is one screen, sound, both analog sticks, exit back to EmulationStation, and a short FPS check.
- Do not assume a fixed SDL display index, a missing right stick, or a particular graphics driver.
- Lower-screen work is separate: first verify output and touch mapping, then isolate the Pip-Boy UI without a second 3D scene.
- Keep game data and generated code or binaries out of Git. Do not mark the port tested until a device run is recorded.
- Preserve upstream attribution and license notices.

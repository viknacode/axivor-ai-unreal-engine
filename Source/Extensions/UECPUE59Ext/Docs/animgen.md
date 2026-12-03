# `animgen` — AI animation (Kimodo text-to-motion, UE 5.9)

Kimodo is a motion diffusion model (NVIDIA) that turns a text description into full-body motion. Unreal 5.9 runs it locally and places the result in Sequencer through the **AnimGen Offline** plugin. Both plugins are Experimental and off by default.

Always start with `animgen_status`. Never say an animation was generated unless the user confirms it or you can see the result.

| Need | Tool |
|---|---|
| Is this machine ready? What is missing? | `animgen_status` |
| Turn the plugins on and tune the settings | `animgen_setup` (restart required) |
| Change where the model runs | `animgen_configure` |
| Generate every outdated section of the open sequence | `animgen_generate_all` |

## What setup involves

`animgen_status` returns the steps in order. Each one depends on the one before it:

1. **Hardware.** An NVIDIA GPU runs a generation in seconds. Without CUDA it runs on the CPU and takes minutes. 32 GB of RAM is the comfortable amount.
2. **Plugins.** `animgen_setup` enables Kimodo, AnimGen Offline and the Python ML packages. The editor must restart.
3. **Python packages.** On the first start with the plugins on, the editor downloads PyTorch (about 5 GB). The editor can look idle for several minutes; the Output Log shows `PipInstall`.
4. **Hugging Face token.** The text encoder is Meta Llama 3 8B, which is gated. The user requests access to `meta-llama/Meta-Llama-3-8B-Instruct`, creates a read token, and pastes it in **Settings > Studio** (or Editor Preferences > Plugins > Kimodo). You cannot set the token: it is never a tool parameter. Ask the user to do it.
5. **Models.** About 20 GB download on the first generation.
6. **Tuning.** `animgen_setup` applies the placement that fits the VRAM found.

## Authoring a generated animation

The user-facing path in Sequencer:

1. Add the character (a Skeletal Mesh actor) to a Level Sequence and open it.
2. Add an **Animation Mixer** track to it.
3. On a mixer layer, add **Generated Animation**. The section lasts five seconds by default.
4. In the section's details, write the description (plain English, one action, e.g. "walks forward, stops and waves with the right hand") and pick quality and seed.
5. Run `animgen_generate_all`, or the user presses Ctrl+Alt+R.

Engine function for step 3, callable through `engine_call_tool`: `AddGeneratedAnimationSectionAsync(Track, LayerIndex, StartFrame, PoseGeneratorClass?)` on the AnimGen Offline mixer extensions toolset (find it with `engine_list_toolsets(filter='AnimGen')`). Steps 2 and 4 have no dedicated Axivor tool yet: use `execute_python` after reading the classes with `engine_describe_toolset`, or ask the user to do them in the Sequencer UI.

## Writing descriptions that work

- Describe the body, not the story: "crouches, then jumps forward" works; "feels scared" does not.
- One or two actions per section. Chain sections for longer sequences.
- English only. Avoid props and other characters; the model only moves one body.
- Results vary with the seed. Offer to regenerate with another seed before rewriting the description.

## Known limits

- **RTX 50-series:** the engine pins PyTorch 2.5.1 for CUDA 12.4. If the first generation fails with a CUDA capability error, set `animgen_configure(model_placement='Cpu')` and tell the user why.
- `animgen_generate_all` starts the work and returns at once. It does not report completion.
- The output is retargeted from Kimodo's own skeleton; a character without an IK Retargeter set up in the section gets poor results.

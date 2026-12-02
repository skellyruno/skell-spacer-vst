# SKELLY — REAL LOCAL JUCE UI SCREENSHOTS (Quick4)

When asked **"current UI"** / **"show the UI"** / **"screenshot"**, the image must be of the **actual compiled JUCE AudioProcessorEditor from this repository's latest C++ source**. Do not generate a concept image, render a WAV audio tool, or relabel an old CI screenshot as current. Check the exact repository and commit first.

**Shared authoritative workflow:** `skellyruno/skellcore-vst-template/docs/PLUGIN_QUICK4_ROLLOUT.md`
**Shared local builder/router:** `skellyruno/skellcore-vst-template/tools/quick4_projects.py`

Default **four** offscreen real JUCE screenshots: main, meaningful control/menu state, active state, and one alternate real color or state. `--full` is optional for bigger responsive/theming audits. Never invent unsupported skins and don't describe a selected dropdown as an open native popup.

**Migration status for THIS repo:** not yet verified with the shared native Quick4 renderer. Before claiming it works, implement a separate opt-in real-editor renderer target that instantiates the actual processor/editor, compile it locally with pinned JUCE/SkellCore, validate the four PNG files and manifest, inspect visual differences, and document the exact current commit. If blocked, explain it explicitly and ask for source/build environment only if not already accessible; never fabricate the current UI.

Keep Windows VST3 build, FL Studio loading, automation, DSP, latency, and CPU validation independently required. **No automatic GitHub Actions screenshot workflow** for everyday UI checks. GitHub can remain source control and independent Windows build fallback.


## Quick4 repository standard (staged adoption)

Use the pinned Quick4 revision in `.quick4/project.json` and the [shared Quick4 standard](https://github.com/skellyruno/quick4/blob/e805e0724ac71ddf58d048eaf4817a8f5660dc99/docs/REPOSITORY_STANDARD.md). Run `python /local/quick4/quick4.py --quick4-tool repo_contract --project . --juce /local/verified/juce --build /local/offline-build`. Resolve all findings, reuse exact cached dependencies and run the appropriate native renderer, inspect/fix/recapture actual scenes, and retain DSP, preset, timing and Windows/FL Studio evidence. Preserve existing project-specific instructions, approved UIs, automation IDs, states and production workflows. A staged contract is not a passed build or release; never merge unverified changes.

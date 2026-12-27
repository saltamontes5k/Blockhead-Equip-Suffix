# Changelog

## [Unreleased]

### Added
- **Opt-in dynamic watcher (v1)** — `[Dynamic] Enabled=1` / `IntervalMs`
  plus a trailing `dynamic` flag on selected `[EquipRules]` lines. Only marked
  rules are watched; v1 polls weather (player only) and optional third-party
  framework scene state (participants in the player's current cell are
  discovered by a throttled cell scan), then refreshes affected actors with
  the engine's full ref-model rebuild so body parts and worn equipment
  re-resolve without an unequip/re-equip. Default `Enabled=0`.
- **`racegroup:<n>` rule clause** — matches any race assigned to numbered
  `[EquipRaceGroups]` bucket `n` (e.g. `racegroup:0`).
- **Universal head override fallback** — `HeadAssetOverrides\{suffix}_{Component}`
  (e.g. `deadcode_Head.nif` + `.egt` and `deadcode_Head.dds`) applies one head
  component to every race/sex, tried after per-race/per-NPC candidates.
- **`[EquipSkillGroups]` — skill/stat threshold layer** — actor-value
  conditions (`Athletics:>=:75`, `Strength:>=:70`, optional `base:` prefix)
  select a suffix by threshold. Sits after `[EquipRules]` and before the
  legacy faction/race groups on both the equipment and body/head paths.
  All conditions on a line are ANDed; first matching line wins; names cover
  the 21 skills, 8 attributes and derived stats. Dynamic AddActorValues
  codes (MenuQue extra skills) use `av:<hexformat>:<op>:<n>`; the code is
  the AV token formID (`GetSkillCode <editorID>`), not a vanilla name.
- **Optional third-party framework hooks** — state-aware clauses for an
  external framework; inert unless that framework is loaded. See the
  framework's support thread for the clause reference.
- **`DebugMisses` setting** — set `DebugMisses=1` under `[Settings]` to log
  body/head assets that found no matching override file (authoring aid,
  default off).

### Documentation
- Removed an obsolete compatibility note about a discontinued earlier project.
- Added a prominent warning that equipment models are only re-evaluated when
  the gear is unequipped and equipped again (or the scene is reloaded). The
  same note is at the top of the shipped INI and README.
- Added a future note about a possible on-demand evaluation mode: more
  intensive, and most useful to mods that change items in quick succession.

### Fixed (verified against Blockhead source and the tes4decomp-public PDB dump)
- **Queued facegen head deadcode** — head overrides needed the actor ref, but
  `TESRace::GetFaceGenData` can run later from `QueuedHead::Run` after hook A's
  shared `g_bodyActorRef` was overwritten by another actor. Hook A now records
  a thread-safe NPC -> actor-ref map; `BodyActorRefFor` falls back to it.
- **Eye overrides restored** — `+0xB8/+0xBC` are `TESModel* eyeLeft/eyeRight`,
  not race texture/tint pointers. `BSFaceGenManager::AttachEyesToHead` renders
  the eyes from these two pointers and `CreateFaceGenHead` skips parts 7/8,
  so the assignments are required. The earlier "race tint" change was wrong
  and has been reverted; the struct now matches Blockhead's
  `FaceGenHeadParameters` field for field (`STATIC_ASSERT` on 0xC4 and on
  every offset).
- **TESModel/TESTexture clones** — allocate through the game constructors
  (`0x46D7E0` / `0x46FFD0`) and release through the destructors
  (`0x46D850` / `0x470040`) instead of `memcpy`ing a live object. Fixes the
  leaked `BSStringT` path buffer and the copied part-specific fields.
- **Version-address confusion** — `0x4E6AA0` seen next to `0x52CD50` in
  Blockhead's data is its editor-build address pair, not a competing hook.
  Blockhead installs the facegen detour with `WriteCall` at call sites and
  never patches `0x52CD50`'s entry, so this plugin's entry trampoline does
  not collide with it.

### Verified
- `ActorBodyModelData` (0x154, bodyParts 0x4C, parentRef 0x150) now matches
  Blockhead's definition exactly — the previous "unverified" note is settled.
- Body model hook arguments: `[esp+0x14]` is the caller's EDI, which is
  `TESNPC::InitParts`' `this` (single caller), so the NPC argument is
  correct. Hook B passes `edi` = `this` of `TESNPC::BuildDefaultModelList`.
- The EGT stub's `cmp esi, 0` is equivalent to the vanilla `cmp esi, ebx`
  (`ebx` is zeroed at function entry) — Blockhead's stub uses the same form.

## [0.1.0-alpha] - 2026-11-26 — Clause Edition

First alpha of the native clause engine. The shipped example INI now carries
commented `[EquipRules]` clause examples while keeping all groups opt-in.

### Fixed
- **Facegen head overrides** — read `FaceGenHeadParameters::models` / `textures` as NiTArray (vtable/data/capacity/firstFreeEntry)
  instead of treating the vtable as a `TESModel**` array. This was the root
  cause of the corrupt head path.
- **`gst:` float comparisons** — parse the right-hand side with `strtod()`
  and compare floats with an epsilon; fractional values such as `0.5` now
  work instead of truncating to `0`.
- **Per-NPC override folder** — reject `GetModIndex() == 0xFF` before
  indexing `modsByID[0xFF]` (out of bounds).
- **Head override default** — align code with README/INI: opt-in, default
  `Enabled=0`.
- **Hook installation** — validate discovered stubs/handlers with
  `VirtualQuery`, check `VirtualProtect` failures, and skip the facegen
  detour when head overrides are disabled.
- **Parser** — reject unknown operators instead of silently treating them
  as `==`.

## [1.0.0] - 2026-08-09

First release.

### Added
- **Suffix override engine** (`[EquipRules]`) — declarative, first-match-wins
  rule set applied to equipment, weapons, and body/head assets.
- **Native clauses**: `npc:`, `race:`, `fac:`, `class:`, `inv:`, `ws:`,
  `cell:`, `qst:`, `qvar:`, `gst:`, `wtr:` — no scripts.
- **Body/head asset overrides** — direct suffix, per-race override folder,
  per-NPC override folder, chaining through Blockhead.
- **`[HeadOverride]`** — opt-in facegen head model/texture overrides.
- **Legacy groups** — `[EquipRaceGroups]`, `[EquipNPCGroups]`,
  `[EquipFactionGroups]`, `[EquipClassGroups]`, `[EquipInvisible]`.
- Loads after Blockhead (alphabetical order) so the hook chain is correct.

### Notes
- Requires only Blockhead. Head overrides should be paired with an engine
  facegen fix (e.g. BlockheadEngineFixes) for stability.

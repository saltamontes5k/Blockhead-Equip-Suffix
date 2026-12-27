# BlockheadEquipSuffix

A state-driven suffix override plugin for *The Elder Scrolls IV: Oblivion*.

A native OBSE plugin (no scripts) that rewrites the model/texture paths of
**equipment, weapons, and the actor's own body/head assets** by appending a
suffix to the original filename. The suffix is chosen by a declarative rule
engine — faction, class, race, inventory, location, weather, quest stage,
quest variable, or game setting — so you can give different NPCs different
gear and bodies purely by dropping files next to the originals.

Built on **Blockhead** (ShadeMe). Requires xOBSE and **Blockhead**.

> ## ⚠️ THE BIG CATCH — GEAR MUST BE UNEQUIPPED AND RE-EQUIPPED
>
> **The game only asks for an equipment mesh when the item is equipped.**
> **If a gear rule becomes true while the item is already worn (weather changes,
> a skill hits its threshold, a quest advances), the model does NOT change by
> itself. The player or NPC must take the item off and put it back on — or
> reload the save / change cell — before the suffix is evaluated again.**
> **This is the #1 reason a gear rule appears to do nothing.**
>
> **Exception — dynamic mode:** a rule carrying the trailing `dynamic` token
> (v1: `wtr:` and optional framework-state rules) is re-evaluated by the
> optional watcher. With `[Dynamic] Enabled=1`, marked gear can update without
> the off/on dance. Unmarked rules still follow the rule above.

## Features

- **Suffix override engine** — one `[EquipRules]` rule set drives every asset
  type: armor/clothing/weapon meshes, body meshes/textures, head
  meshes/textures, and body EGT.
- **Native clauses** — the rules come straight from the INI; no scripts or extra rule systems to install: `fac:`, `race:`, `class:`,
  `npc:`, `inv:`, `ws:`, `cell:`, `qst:`, `qvar:`, `gst:`, `wtr:`, `dead` / `alive`.
- **Body/head asset overrides** — per-race and per-NPC override folders, the
  same way Blockhead's body/head overrides work, but driven by the rule
  engine (any race with a `_{suffix}_` file is matched automatically).
- **Opt-in head override** — per-NPC facegen head mesh/texture overrides
  (`[HeadOverride]`).
- **Legacy groups** — `[EquipRaceGroups]`, `[EquipNPCGroups]`,
  `[EquipFactionGroups]`, `[EquipClassGroups]`, `[EquipInvisible]` as in the
  original BES.
- **Skill / stat groups** — `[EquipSkillGroups]`: threshold rules on any
  ActorValue (skills, attributes, derived stats), below clause rules and above
  legacy faction/race groups.
- **Opt-in dynamic watcher (v1)** — mark a rule with a trailing `dynamic`
  token and set `[Dynamic] Enabled=1`; only those rules are re-evaluated live.
  v1 watches `wtr:` (player only) and scene state exposed by an optional
  third-party framework (see that framework's support thread for its clause
  reference). A state change rebuilds the affected actor's body and worn
  equipment.
- Loads **after** Blockhead so the hook chain is always set up correctly.

## Requirements

1. [Blockhead](https://github.com/ShadeMe/Blockhead)
2. xOBSE (OBSE 0021+)
3. Oblivion 1.2.416

## Installation

1. Install Blockhead.
2. Copy `BlockheadEquipSuffix.dll` and `BlockheadEquipSuffix.ini` to
   `Data\OBSE\Plugins\`.
3. Optionally copy `_invisible.nif` to `Data\Meshes\` (used by
   `[EquipInvisible]`).

## How it works

A rule in `[EquipRules]` maps a **suffix** to one or more clauses. When an
NPC's equipment or body/head asset is being applied, the plugin evaluates the
rules top-to-bottom and the **first rule whose clauses all pass** selects the
suffix. The suffix is appended to the asset filename before its extension:

```
Data\Meshes\Armor\Chainmail\M\Greaves.NIF     -> Greaves_blade.NIF
Data\Textures\Characters\Imperial\HeadHuman.dds -> HeadHuman_blade.dds
```

Whatever file actually exists is used; missing suffixed files fall through to
the vanilla asset. This means a single rule can drive gear *and* body/head
changes at once — the file's location decides what it overrides.

### When rules are evaluated

Evaluation is not continuous. The plugin runs when the game asks for a mesh or
texture: on equip, a fresh 3D build (loading a save, entering a cell), or a
body rebuild. **For gear, the player or NPC must unequip and re-equip the item
after its condition changes** (or reload / change cell). Body and head pieces
are checked when that body is rebuilt — for example when an NPC dies.

### Dynamic mode (v1: `wtr:` + optional framework state)

Optional and **off by default**. Turn it on and mark only the rules that must
live-update:

```
[Dynamic]
Enabled=1
IntervalMs=250
```

```
[EquipRules]
dynrain=npc:00000007,wtr:rain,dynamic
```

- Only rules carrying the trailing `dynamic` token are watched. Every other
  rule stays on the on-request path above. `dynamic` is a rule flag, not a
  clause, so first-match ordering is unchanged.
- v1 watches two sources only: **weather** (`wtr:`) for the **player**, and
  the scene state exposed by an optional third-party framework for participants
  in its scenes (see that framework's support thread for the clause
  reference). Other actors pick up weather changes on their next equip/load.
- The check runs at `IntervalMs` (default 250 ms, clamped 50–5000) from
  xOBSE's main-loop hook. It compares snapshots and only rebuilds actors whose
  state actually changed; no per-frame scan of all actors or all rules.
- A state change triggers the engine's full ref-model rebuild
  (`TESNPC::ReplaceRefModel`), so body parts and worn equipment are
  re-resolved and the new models are loaded. This is heavier than the normal
  equip path and may briefly hitch.
- NPC participants are discovered by a throttled (500 ms) scan of the player's
  current cell object list: loaded NPCs carrying the framework's participant
  marker are added to the watched set. Creatures and actors outside the cell
  are not scanned.
- A `dynamic` rule with no watched source clause (`wtr:` or a supported
  framework state clause) cannot be watched in v1; it is logged and ignored
  by the watcher.
- This is **more intensive** than the normal on-request path: state is polled
  on a timer and an actual change reloads the affected models. Mods that
  change items in quick succession benefit from it most.
- A visible test with no art: mark a rule for a worn Daedric greaves variant
  (e.g. `greaves_dynrain.nif` beside `Armor\Daedric\m\greaves.nif`), set
  `dynrain=npc:00000007,wtr:rain,dynamic`, then force rain (`fw 00038EF2`).

## The rule engine — `[EquipRules]`

```
[EquipRules]
<suffix>=<clause>, <clause>, ...       ; all clauses ANDed
```

Clauses are evaluated against the NPC base form and/or the ref. First rule in
the file that matches wins.

### Clause reference

| Clause | Meaning |
|---|---|
| `npc:<hexformid>` | NPC base form ID matches |
| `race:<name\|hexfid>` | race display name (case-insensitive) or form ID |
| `racegroup:<n>` | race is a member of `[EquipRaceGroups]` group number `n` (e.g. `racegroup:0` matches the races listed on `0=...`; test build) |
| `fac:<hexformid>` | NPC is in the faction (form ID) |
| `class:<hexformid>` | NPC's class matches (form ID) |
| `inv:<hexformid>:<op>:<n>` | inventory count of the item vs `n` (gold = `Gold001`, `0000000F`) |
| `ws:<hexformid>` | actor's current worldspace matches |
| `cell:<hexformid>` | actor's current cell matches |
| `qst:<hexformid>:<op>:<n>` | quest's current stage vs `n` |
| `qvar:<hexformid>:<var\|idx>:<op>:<n>` | quest script **variable** runtime value |
| `gst:<editorID>:<op>:<n>` | numeric **Game Setting** value |
| `wtr:<hexformid\|name>` | current weather form ID or precipitation (`none/clear/cloudy/rain/snow`) |
| `dead` / `alive` | actor is dead / alive (per-actor; an actor ref is required) |

Operators: `== != < <= > >=`.

`qvar:` compares as an integer; `gst:` compares floats with an epsilon.
Quest-variable names are case-insensitive. A trailing `dynamic` token on a rule
is a flag for [Dynamic] mode, not a clause (see above).

### Equipment / weapon examples

```
; Rich player -> Cuirass_rich.nif / WaalxSword_rich.nif
rich=inv:0000000F:>:10000

; In any of the Oblivion plane worlds
; (one rule per worldspace - clauses AND, so "ws:A, ws:B" never matches;
; duplicate "plane=" rules with the same suffix give "any of" behavior)
plane=ws:0003E50A
plane=ws:0001D0BC
plane=ws:0003F551
plane=ws:0004A99F
plane=ws:0002C5E4
plane=ws:0004FAED
plane=ws:0005222A
plane=ws:00099C15

; Rainy weather
rain=wtr:rain

; Quest branch (Glarthir / Paranoia, quest 00028D83, stage 50 = help,
; 70 = told the guards, customize his look a bit)
gally=npc:000294C3,qst:00028D83:>=:50,qst:00028D83:<:70
gtattle=npc:000294C3,qst:00028D83:>=:70

; GMST-gated gear
slowmo=gst:fGlobalTimeMultiplier:==:0.5

; Race-variant weapon (High Elf holds WaalxSword -> WaalxSword_elf.nif)
elf=race:High Elf

; NPC-variant weapon (the player -> WaalxSword_pconly.nif)
wpn_pconly=npc:00000007
```

### Body / head asset examples

```
; BLADES demo: every Blades member gets a scarred head texture.
; Faction FormID 000274AB (verified). Author:
;   Textures\Characters\Imperial\HeadHuman_blade.dds
;   Textures\Characters\DarkElf\HeadDarkElf_blade.dds
;   ... (per race) ...
blade=fac:000274AB

; Race-variant body texture (Orcs)
orcbody=race:Orc
;   -> Textures\Characters\Orc\Male\UpperBodyMale_orcbody.dds

; Body mesh via the per-race override folder (one rule, any race)
brute=fac:0002347A
;   -> Meshes\Characters\BodyAssetOverrides\PerRace\M\Orc_brute_UpperBody.NIF
;   -> Meshes\Characters\BodyAssetOverrides\PerRace\M\Imperial_brute_UpperBody.NIF

; Dead actor -> skeleton body parts / skull head (suffix deadcode)
;   Author *_deadcode body meshes and (optionally) HeadAssetOverrides\deadcode_Head.*
deadcode=dead
```

## Body / head asset overrides

Body and head assets are resolved at Blockhead's override points (body
texture, body model, body EGT, and the facegen head path). For a matched
suffix, the plugin tries, in order:

1. **Direct suffix** — `{base}_{suffix}.{ext}` next to the original.
2. **Per-race override folder** —
   `Data\Meshes\Characters\{Body|Head}AssetOverrides\PerRace\{M|F}\{Race}_{suffix}_{Component}.{ext}`
   (also under `Data\Textures\...` for textures). Any race with a
   `_{suffix}_` file is matched automatically — no per-race rules needed.
3. **Per-NPC override folder** —
   `...\PerNPC\{Plugin}\{FormID:08X}_{suffix}_{Component}.{ext}`.
4. **Universal head fallback** (head components only) —
   `Data\Meshes\Characters\HeadAssetOverrides\{suffix}_{Component}.{ext}` and the
   matching `Data\Textures\...` path. One file serves every race and sex. It is
   tried after the per-race/per-NPC candidates; e.g. `deadcode_Head.nif` +
   `deadcode_Head.egt` and `deadcode_Head.dds`.
5. Otherwise the chain passes through to Blockhead's own per-race/NPC/gender
   override system.

Body components: `UpperBody`, `LowerBody`, `Hand`, `Foot`, `Tail`.
Head components: `Head`, `EarsMale`, `EarsFemale`, `Mouth`, `TeethLower`,
`TeethUpper`, `Tongue`, `EyesLeft`, `EyesRight`.

### `[HeadOverride]`

The facegen head override runs inside the live facegen pipeline and is
opt-in and **off by default**:

```
[HeadOverride]
Enabled=1
```

While OFF the facegen detour is a pure passthrough. Enable it only with real
`_blade`-style head assets, and pair it with an engine facegen fix (see
Requirements) for stability. Tbh do this even for regular blockhead.

## Legacy groups

```
[EquipRaceGroups]     0=Orc,Nord,Dremora        ; -> Greaves_0.nif
[EquipNPCGroups]      pconly=00000007           ; -> Greaves_pconly.nif
[EquipFactionGroups]  <suffix>=<hexformid>,...
[EquipClassGroups]    <suffix>=<hexformid>,...
[EquipInvisible]      <formid>[=<slots to keep>]
```

`[EquipInvisible]` hides equipment slots on specific NPCs. A plain formID
hides everything; `formid=Weapon` keeps only the weapon visible. Slot names:
`Head Hair UpperBody LowerBody Hand Foot RightRing LeftRing Amulet Weapon
BackWeapon SideWeapon Quiver Shield Torch Tail`.

## Skill / stat groups — `[EquipSkillGroups]`

A threshold layer that sits **after** `[EquipRules]` and **before** the legacy
faction/race groups, on both the equipment and body/head asset paths. Use it
for look changes driven by an actor's skills or stats — e.g. high Athletics or
Strength choosing a different suffix, inspired by vanilla's skill-based NPC
comments.

```
[EquipSkillGroups]
<suffix>=<ActorValue>:<op>:<n>[, <ActorValue>:<op>:<n> ...]
```

- All conditions on a line are ANDed; lines are tested top-to-bottom and the
  first match wins. Duplicate lines with the same suffix give OR behaviour.
- `base:<ActorValue>:<op>:<n>` tests the base (unmodified) value; without
  `base:` it tests the current actor value (buffs and damage included).
- Names are case-insensitive; spaces, underscores and hyphens are ignored
  (`Heavy Armor` = `heavyarmor` = `Heavy_Armor`).
- ActorValue names include the 21 skills (`Athletics`, `Armorer`, `Blade`, ...
  `Speechcraft`), the 8 attributes (`Strength`, `Intelligence`, `Willpower`,
  `Agility`, `Speed`, `Endurance`, `Personality`, `Luck`) and derived stats
  (`Health`, `Magicka`, `Fatigue`, `Encumbrance`, plus the rest of the
  ActorValue enum).

### Mod-added Actor Values (AddActorValues / MenuQue extra skills)

Custom skills registered through AddActorValues have no fixed ActorValue
index. Their *dynamic code* is the AV token's formID, so address one with
`av:<hexcode>`:

```ini
; dynamic code read from MenuQue's GetSkillCode <AV token editorID>
mediumarmor=av:0012ABCD:>=:50
```

Get the code from MenuQue's `GetSkillCode <AV token editorID>` command (or
from xEdit); it is load-order dependent, so recheck it after changing load
order. A dynamic condition only does anything while `AddActorValues.dll` is
loaded, and the code is only passed to the engine when a form with that
formID exists. `base:av:<hexcode>:<op>:<n>` reads the base value. A custom
skill stored only as a TESGlobal/script variable is not an ActorValue and
would need a different mechanism.

```ini
athletic=Athletics:>=:75        ; -> Cuirass_athletic.nif
strong=Strength:>=:70           ; -> Cuirass_strong.nif
bulky=Athletics:>=:60,Strength:>=:60
basearmor=base:Armorer:>=:60
mediumarmor=av:0012ABCD:>=:50  ; placeholder code
```

Current precedence on the equipment path: `[EquipInvisible]` →
`[EquipNPCGroups]` → `[EquipRules]` → **`[EquipSkillGroups]`** →
`[EquipFactionGroups]` → `[EquipRaceGroups]` → `[EquipClassGroups]`. The
body/head path uses the same order starting at `[EquipNPCGroups]`.

## Compatibility

- **Blockhead** — required; the plugin chains through Blockhead's equipment
  and body/head override systems. When both the plugin and Blockhead have an
  override for the same body/head asset, Blockhead's per-race/NPC/gender
  folders win (the plugin's suffixed path is preserved when Blockhead has no
  override).
- **BlockheadEngineFixes** — compatible; recommended for facegen stability. Find it on github
- **Other frameworks** — no known conflicts. Rules only rewrite asset paths, so
  an integration that doesn't work is inert rather than destructive.

## Build

Requires Visual Studio 2022 with the xOBSE SDK (as a sibling of this repo's
parent). Open `src\BlockheadEquipSuffix.sln` and build Release/Win32.

## License

MIT — see LICENSE

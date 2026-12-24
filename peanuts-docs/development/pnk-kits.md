# .pnk build kits

A `.pnk` file is a build kit for one game in one file, which a player imports on the phone: the game's `game.tsv` and other profile
tables, its shader tables, its prewarm seeds and, when it has them, its on-screen controller layouts. Like the kits of
[BUILD-KITS.md](BUILD-KITS.md) it is data only: no code, no game data, no keys. Unlike them it carries its own manifest, digests and
signature, and the app checks them when it is imported.

The format (the archive's rules, `kit.toml`, the modules, the trust tiers) is defined by
[pnk-crates](https://github.com/davdxpx/pnk-crates), licensed GPL-3.0-only. The app links those crates in its Rust library
`libpeanuts_pack.so` ([rust.md](rust.md)), vendored in `third_party/rust-vendor/pnk-*` at the commit `crates/Cargo.toml` names. This page
says only what this app does with a kit.

## Importing

**Import a file** on **Settings › App › Build kits** takes a kit, and so does **Import .pnk kit** on the page of a game the app has no
profile for, which refuses a kit of another game. `KitFile` reads what the file is from what it holds, not from its name: a `.pnk`, an older
`.zip` kit, a mod kit or a companion each go their own way, and a raw `profile.bin` is refused.

The library reads and checks the kit (`PnkNative`, `PnkImporter`), and `Kits.pnkCodeProblem` refuses one that is not signed and changes the
game's code. What the player is asked depends on the kit:

- signed: one question, and it goes in;
- not signed (tier 2), and the feed has a signed one of the game: the signed one is offered first;
- not signed, and there is none: it goes in only once **I trust this file** is on. Every file asks again;
- an older `.zip`: the signed kit first, else `OldKit` makes a `.pnk` of it on the device (`crates/android-pack-jni/src/oldkit.rs`), which is
  then a kit from a file like any other.

Every way ends in `KitWork.put`. The kit is unpacked into a new folder, recorded there (`.installed.json`) and only then takes the place of
the one before (`PnkStore.install`), in `files/peanuts/pnk/<title ID>/`. The kit it replaced stays beside it as `<title ID>.prev`, and the
game's versions have **Go back to** it (`PnkStore.goBack`). The bin on the page removes both.

A kit from a file is never replaced by itself. Its maker chose its version, so the number says nothing: the feed offers the signed kit
whatever the two numbers are (`FeedEntry.fromFile`), until the player keeps the file, and then again only for a newer signed one
(`PnkFeedClient.hold`). When both hold the same modules, the built game is recorded as built with the signed one and asks for no build.

## What a kit needs of the app

A kit names the app features it does not work without in `kit.toml`'s `[abi] needs`. The app has its own list, `FEATURES` in
`crates/android-pack-jni/src/lib.rs`, beside the baseline window. Only the two lists decide whether the app can use a kit. The app's version
name does not, so a build from source and a fork are judged by what they can do. `min_app` is the release those features come with, in words
for the player.

A change of the app that kits rely on (a new `game.tsv` key, a fix a game does not start without, a new shader archive reader) adds its name to
`FEATURES` in the same pull request, and a row to `catalog/features.tsv` of peanuts-kits. A name is lower-case words joined by `.`, `-` or `_`,
and is never removed or given another meaning.

The feed (`PnkFeedClient`) lists the newest version of each kit and, under `older`, the newest version for apps that cannot use that one. So an
app gets the newest kit it can use, and its versions say which one waits for a newer app. A kit picked by hand that needs more than the app
has is not used, and the app says so. After an update of the app the kept feed is read again with the new list, without the network.

A game whose tables the app carries itself counts as having the newest version of the app's own notes (`Kits.ownVersions`), so only a kit
newer than those is an update.

The feed is off in a release until the player allows it, and on in every other build. The setup's last step asks, and **Download** on
**Settings › App › Build kits** changes it. That also says which kits `KitsAhead` keeps on the device: only their files come, and no game
changes until the player updates it.

## What a build does with it

The packer places an installed kit over its `games/<title ID>/` (`PnkStore.placeForPack`), starting each time from that folder as the APK had
it, kept beside as `<title ID>.pnk-base`:

- `profile/game.tsv` becomes the game's `game.tsv`, and the pack step writes the host's `profile.bin` from it (`--own-profile`,
  `scripts/pack_android.py`). A kit for a game the APK lacks therefore needs a `game.tsv` with the game's memory keys.
- The other `.tsv` tables of `profile/`, the tables of the kit's one shader set (`shaders/<set>/`) and the seeds (`seeds/`), at their paths.
- Code: `game.tsv` is more than settings. Some of its rows change the game's code or write into its memory: the rows the rewriter reads
  (`fps_decouple`, `variant`), the code plans and memory rows (`fpslocker_plan`, `aspect_plan`, `fps_steps`, `drs_ctl`, `window_fn` and the
  others in `PnkStore.CODE_KEYS`), `cheats`, and the game's arguments and environment. A kit that is not signed must have the game's own rows of those keys, and only the app's own
  `patches.tsv`, byte for byte, as an unsigned build kit (`Kits.tablesProblem`). Its `game.tsv` must also be UTF-8 text of this game, with no
  control character but tab and line ends, and only `profile/` may hold a `game.tsv` or `patches.tsv`; a shader set and the seeds place only
  their known file names. Any other
  is refused at import (`Kits.pnkCodeProblem`) and again at the build. A `.py` file anywhere is refused.
- The launcher reads the kit's `game.tsv` too (`PnkStore.overlayIndex`), so a game that exists only as a kit has its recommended settings
  (`recommend`). Its own switches (`option`, `option_group`, `option_patch`) count only in a signed kit, for they set the game's environment and
  may write code words. The 3D scene and Resolution presets (`scene_scale`, `scene_arg`, `res_preset`) of a kit are not read yet.
- Not placed: the kit's compiled `profile.bin`, `runtime.toml`, `patches.toml` and `anchors.toml`. Nothing in the packer or the host reads them,
  so of the capabilities a kit asks for only its game settings (`runtime_tuning`) do anything, and the sheet says so.

The pack records the kit it was built with (`pnk.tsv`: its id, version and content digest). A kit installed, updated or removed since makes the
game need a build (`Kits.fix`), and a build of a game with no kit any more puts the APK's folder back (`PnkStore.unplace`) and drops a
`profile.bin` the kit's build wrote.

## Trust

The app bundles no key: its calls use an empty trust policy (`TrustPolicy::default()` in `crates/android-pack-jni/src/lib.rs`). So every
kit, signed or not, is tier 2 on the phone and needs the player's yes on its sheet. The project's root key is made by the owner; bundling it
is a separate change.

## Controller layouts

A kit can bring layouts for its game in `ux/*.pnc`. They are kept as the game's kit layouts (`KitLayouts`), apart from the player's own, and
the game's page chooses between **Standard**, **Yours** and each kit layout ([Settings: Game](../players/Settings-Game.md)). A kit layout is
never changed: an edit goes into the player's own layout. **Remove kit** removes them too.

## Making and checking a kit

`kitctl pack` in [peanuts-kits](https://github.com/davdxpx/peanuts-kits) writes a `.pnk` from a kit folder. Never put a signing key into a kit
or a commit. The checks here:

- `tests/test_pnk_importer.py`: `PnkImporter` and `PnkStore` on the JVM against the library's answers for made-up kits
  (`crates/android-pack-jni/examples/pnk_ops_json.rs`), placing and removing, the patch tables rule, and the baseline window
  (`EPOCH_FLOOR`, `EPOCH_CURRENT` in `lib.rs` are `packer/env_switches.py`'s `window()`).
- `tests/test_pnk_feed_client.py`: the feed, which version an app is offered, and what a kit's `game.tsv` gives the launcher.
- `cargo test --workspace --locked` in `crates/` ([rust.md, Checking a change](rust.md#checking-a-change)).
- `KitLayoutsJvmTest` and `PncJvmTest` (`tests/test_touch_controls.py`) for the controller layouts.

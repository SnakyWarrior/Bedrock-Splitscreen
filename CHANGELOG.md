# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [2.5.2] - 2026-12-22

The mod installs from LeviLauncher's store again, and every controller works in the menus.

### Fixed

- **The mod installs from LeviLauncher's store again**: its `lip.toml` still said 1.4.0, so the store refused every newer release.
- **Each controller opens its own player's Split screen menu** when the controllers look the same to the game (on Linux they all can): Home or Select on player 2's opened player 1's menu.
- **Any controller works in the title screen**: only the first one the game found did. Press a button on another one and it takes over; whoever opens the world is player 1.
- **Lists are no longer cut short** (the Creative inventory's items, for one) for a player whose interface size is different from player 1's.

## [2.5.1] - 2026-12-13

The controls come back after the Split screen menu in a paused game.

### Fixed

- **Closing the Split screen menu over a paused game no longer locks the controls**: playing alone, neither the controller nor the mouse and keyboard did anything afterwards.
- Holding Select over the pause menu no longer opens the Split screen menu on top of the game's Social screen; the pause menu has its own Split screen button.

## [2.5.0] - 2026-12-13

The Split screen menu opens without the Home button.

### Added

- **Hold Select for a second and a half to open the Split screen menu**, the same as Home: Steam's Big Picture and SteamOS / Bazzite game mode keep the Home button for themselves.

### Fixed

- **Choose your player stays open for its full 10 seconds**: with two players it closed after 5, with three even sooner.

## [2.4.3] - 2026-12-13

One steady crosshair per player.

### Fixed

- **The crosshair no longer flickers between two places** when the players have different interface sizes: each player's is drawn with their own size.

## [2.4.2] - 2026-12-13

The mod loads on Linux again.

### Fixed

- **The mod loads on Linux with BedrockOnLinux again**: since 2.1.0 it needed `GameInput.dll`, which is turned off there, so LeviLamina refused the whole mod ("Module not found"). It now also reads controllers through `GameInputRedist.dll`, like the game, or through XInput when there is neither.

## [2.4.1] - 2026-12-12

The mod's menus work on Direct3D 11 too.

### Fixed

- **The mod's menus show on PCs where Minecraft runs on Direct3D 11** (Choose your player, Split screen): they opened without being drawn, so joining as a second player seemed to do nothing.

## [2.4.0] - 2026-12-12

Every player sets how big their own HUD and menus are.

### Added

- **Interface size** (Split screen menu > Settings): split screen makes the interface small, so each player can make their own **HUD** and **Menus** bigger with - and +, from 0 (the game's size) to +4, never bigger than the interface of one player with the whole window. Saved for the next time.

### Changed

- **Choose your screen**: a player you push out of the way keeps half of the window whenever a half is free, instead of shrinking to a quarter.

### Fixed

- **Settings and the other new-style menus of players 2 to 4** fill their own part of the screen: they were drawn with player 1's interface size, so they came out too small or too large when the sizes differed.

## [2.3.0] - 2026-12-12

Choose your own part of the screen, and three players fill the whole window.

### Added

- **Choose your screen** (Split screen menu > Settings): pick the quarter you play in with the d-pad and A, or, with fewer than 4 players, a half with X. Whoever is there moves to a free quarter next to it; a part nobody plays in stays black.

### Changed

- **Three players use the whole window**: player 1 gets the half the game left black, and every player's interface (HUD, menus) is sized for their own part.

### Fixed

- **The mouse in Settings and the other new-style menus** clicks where it points when player 1 is not in the top left part of the screen.
- **No freeze after a controller moves to another player** (Swap in the Split screen menu), followed by removing players: controllers, mouse and keyboard stopped responding.
- **No crash when leaving a world** with three players.
- **Vibrant Visuals with three players** no longer crashes.

## [2.2.0] - 2026-12-09

### Added

- **Vibrant Visuals: every player's own cloud shadow**, instead of player 1's.
- **Home closes the menu** it opened, and **Esc** closes player 1's menu.

### Changed

- **Menus are as large as the game's interface with the whole window**, not a split screen player's smaller one; a menu that does not fit in its player's part of the screen shrinks just enough to fit.
- An open menu follows its player's part of the screen when players join or leave.

### Fixed

- **Home on controllers in XInput mode** (8BitDo, GameSir and other non-Microsoft pads) works, and with several of them each one's Home opens its own menu.
- Vibrant Visuals: player 2's own shadow no longer follows player 1 when player 1 moves.

## [2.1.0] - 2026-12-09

Vibrant Visuals in split screen, and controllers read the way the game reads them.

### Added

- **Vibrant Visuals in split screen**, for 2 to 4 players: every player gets their own first-person shadow, water and sky lighting, and water caustics no longer flicker while a player is paused. With 3 or 4 players the game's reflections are turned off while they play (they come back when fewer play), so the picture fits in what the renderer can draw.
- **Home on a Switch Pro controller** (and pads in Switch mode) opens the menus, like the Xbox and PS buttons.
- **Home on a controller that is not playing** opens Choose your player, like Start.
- **Button pictures for your controller**: the menu's hints show PlayStation, Switch or Xbox buttons, depending on the controller that moves it.

### Changed

- **Controllers are read through GameInput, like the game itself**, so every controller the game takes can move the mod's menus, Switch and PlayStation pads included.
- The old menus made of the game's forms are gone; every controller uses the new menu.

### Fixed

- Closing the Microsoft sign-in window of **Login with Xbox** no longer adds a local player: the controller stays out and can ask again.
- Vibrant Visuals no longer turns itself on when a second player joins with normal graphics.
- No crash when the game drops Vibrant Visuals with 3 or more players.

## [2.0.0] - 2026-12-04

Bedrock Splitscreen 2: a menu of its own in the game's Ore UI look, and every player with their own Microsoft account.

### Added

- **A new Split screen menu**, drawn by the mod over the game in the game's Ore UI look (its own pictures and Minecraft fonts, pixel for pixel at the game's interface scale):
  - **Home** (the Xbox / PS button) opens it for a playing controller, centred on that player's part of the screen.
  - **Players** and **Settings** tabs, switched with LB / RB. Players: swap with another player, remove one (red X), free player 1's controller (red controller button). Settings: the layout, top and bottom or side by side.
  - Only the controller that opened it moves it, and its player stands still meanwhile. Every controller can have its own menu open at the same time.
  - Your own row looks pressed and shows the map arrow; the other players show the square marker of the locator bar, each in their colour in the game. Players who are not playing show Ore UI's profile icon. Only "No controller" is still shown as a tag.
- **Choose your player** opens at once when a free controller presses Start, even while the game is paused (the pause screen stays and the world keeps running, so the player joins right away). It lists Login with Xbox, the remembered accounts, the local players and the players already playing; picking a playing player takes them over and frees their controller. It closes by itself after 10 seconds, with the countdown next to the title. A controller that is joining cannot open it again until its player is in the world.
- **Players 2-4 with their own Microsoft account.** **Login with Xbox** opens the mod's own Microsoft sign-in window (or a code at microsoft.com/link without WebView2). The player joins with that account's own token: its gamertag, its own character in the world, its Dressing Room look, saves and purchases. Signed-in accounts are remembered (`players.txt`) and listed in the menus to sign in again without a window.
- `ownAccount` in the mod's `config.json`: each game instance can sign in with its own Microsoft account via a sign-in window in the game (or a code at microsoft.com/link as a fallback), independent of the Xbox app. Online features (Realms, friends, profile) use that account.
- `askAccount` in the mod's `config.json` (off by default): the game shows Windows' Xbox sign-in window at start, so each game instance can use its own account instead of the Xbox app's.
- Settings > Profile shows **Sign out** and **Switch accounts** (the game hides them on Windows); the game's next sign-in shows the Windows account picker.
- The game's own settings show their split screen options: Video > Split Screen (top and bottom or side by side), the split screen HUD opacity and player names.

### Changed

- The project is now called **Bedrock Splitscreen**.
- The first controller is player 1's when a world opens (it used to wait for Start to choose a player). It comes back to player 1 whenever no world is open, even if it was given to another player or freed, so it works in the main menu.
- The mod reads the controllers itself (XInput), so Home works and the menus answer only their own controller.
- Accounts are never swapped with or taken over by other players, so a sign-in never passes to someone else.

### Removed

- The Split screen and controller buttons in the pause menu (Home opens the menu now), and the P1-P4 pictures and the "You", "Player 1", "Playing" and "Not playing" tags.
- The short messages above the hotbar after menu choices.

### Fixed

- A player left in the world by a dropped join is sent away before the next one joins (ServerIdConflict).
- A freed controller can join at once, without waiting for another controller to join first.
- Picking any player in the Split screen menu swaps controllers again, accounts included.
- A crash at world entry with account players.

## [1.4.0] - 2026-11-11

### Added

- The menus follow the game's language (16 languages, including Chinese, Japanese and Korean).

### Changed

- The disconnect-controller button takes the controller at once, so a stick held a moment later no longer keeps player 1 moving.
- Status tags grow with their text, so longer translations fit.

### Removed

- The F7 shortcut (it clashed with other mods' keys); the Split screen menu opens from the pause menu.

### Fixed

- After player 1 had used a controller, the game's "Join as Player" prompt never showed again in that world (the mod closed the game's toast screen together with the pause menu).

## [1.3.0] - 2026-11-10

### Added

- Alone in a world with a controller, the pause menu shows a red controller button instead of the Split screen button: it takes player 1's controller away so it can choose another player.
- Open Split screen menus refresh for every player when the layout, the players or their controllers change.
- The log of the run before is kept as `splitscreen.prev.log`, so a crash can still be reported after the game restarts.
- A Patreon link, for anyone who wants to support the mod (it stays free).

### Changed

- The Split screen button only shows with several players.
- Swapping players no longer shows "left the game" / "joined the game" in chat.
- The world no longer tries to pause when every player is in the pause menu (the game does not allow it with several players).
- Built against the newest LeviLamina 26.60, falling back to 26.60.5.

### Fixed

- The game froze when a player opened the pause menu with two or more players.
- The game crashed when a player left after the pause menu had been closed by the mod.
- The game hung when a controller pressed start while the world was paused.
- Pressing the Split screen button as player 2 opened player 1's menu.
- After taking player 1's controller away, player 1 kept walking or turning by itself.
- A player could stay in spectator mode after choosing who plays.
- A new player that the game dropped at once is joined again.
- The pause menu buttons did nothing until the pause menu was closed in a one-player world.

## [1.2.0] - 2026-11-10

### Added

- Choose who plays: press start on a free controller and the screen splits, with the new player's part black and a menu until you choose a saved local player (each with their own inventory), player 1, or a player who lost their controller. The menu closes by itself after 10 seconds.
- A Split screen menu, opened by the name tag button in the pause menu (next to the small buttons under Save & Quit) or F7: choose the layout (top and bottom or side by side), take another player's place, remove players, and take player 1's controller away so it can choose another player.
- Menus in the style of the game's new UI, with P1-P4 pictures in each player's own colour and status tags (Player 1, Playing, No controller, Not playing, You).
- The world pauses when every player is in the pause menu.
- A short message above the hotbar after each choice.

### Changed

- In a world, controllers no longer go to player 1 by themselves; a controller that is already connected when you enter a world waits for start to be pressed.
- Controllers ask who is playing again in every world instead of keeping their player from the last one.
- While a new player is being chosen, the player that holds their part of the screen waits in spectator mode, and its "joined", "left" and appearance chat lines are hidden.
- Built against LeviLamina 26.60.5.

### Fixed

- Leaving and re-entering a world after playing split-screen crashed (LeviLamina kept a pointer to a player that had left).
- Reconnecting controllers could open more than four controller slots and crash.
- A new player who joined on a controller slot unplugged long before was removed at once.

## [1.1.1] - 2026-11-09

### Added

- The "Controller lost connection" prompt shows how many seconds are left before that player is removed.

### Changed

- F8 no longer adds a player: a player without a controller could not be removed.

### Fixed

- The game crashed when a player without a controller was removed after 20 seconds.

## [1.1.0] - 2026-11-09

### Added

- Press a button on a free controller to join (the game's own join prompt), as on Xbox.
- A player whose controller stays disconnected for 20 seconds is removed.
- F9 writes the controller-to-player table to the log.

### Fixed

- Controllers that also report mouse or keyboard input (e.g. 8BitDo, GameSir) were all given to player 1.
- A reconnected controller takes back the free player instead of being ignored.
- F8 adds the player on the first free controller slot.

## [1.0.1] - 2026-11-09

### Fixed

- One F8 press could add several players at once.

## [1.0.0] - 2026-11-09

### Added

- Local split-screen on Minecraft Bedrock for Windows 1.26.60 (LeviLamina 26.60 client).
- F8 adds a player (up to 4).
- Each controller gets its own player.
- Call sites are detected by code pattern, not fixed addresses.

[Unreleased]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.5.2...HEAD
[2.5.2]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.5.1...v2.5.2
[2.5.1]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.5.0...v2.5.1
[2.5.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.4.3...v2.5.0
[2.4.3]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.4.2...v2.4.3
[2.4.2]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.4.1...v2.4.2
[2.4.1]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.4.0...v2.4.1
[2.4.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.3.0...v2.4.0
[2.3.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.2.0...v2.3.0
[2.2.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.1.0...v2.2.0
[2.1.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v2.0.0...v2.1.0
[2.0.0]: https://github.com/SnakyWarrior/Bedrock-Splitscreen/compare/v1.4.0...v2.0.0
[1.4.0]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.2.0...v1.3.0
[1.2.0]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.1.1...v1.2.0
[1.1.1]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.1.0...v1.1.1
[1.1.0]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.0.1...v1.1.0
[1.0.1]: https://github.com/SnakyWarrior/SplitScreenMod/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/SnakyWarrior/SplitScreenMod/releases/tag/v1.0.0

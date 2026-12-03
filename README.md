<p align="center"><img src="docs/logo.png" alt="Bedrock Splitscreen" width="640"></p>

# Bedrock Splitscreen

Local split-screen for **Minecraft Bedrock on Windows**: up to 4 players on one PC, each with their own controller.

Minecraft Bedrock already contains split-screen (it is used on Xbox), but the Windows version switches it off. This [LeviLamina](https://github.com/LiteLDev/LeviLamina) mod (`SplitScreenMod`) switches it back on, and lets every player sign in with their own Microsoft account, as on a console.

<p align="center"><a href="https://www.patreon.com/PantelisKonstantinidis"><img src="https://img.shields.io/badge/Support%20on-Patreon-F96854?logo=patreon&logoColor=white" alt="Support on Patreon"></a></p>

![Two players in split-screen on PC](docs/screenshot.png)

## Features

- **Choose who plays.** Press start on a free controller: the screen splits and the new player's part stays black with a menu until you choose a saved local player (each keeps their own inventory), player 1, or a player whose controller was lost. The menu closes by itself after 10 seconds.
- **Split screen menu.** The name tag button in the pause menu opens it: pick the layout (top and bottom or side by side), take another player's place, remove a player, or take player 1's controller away so it can choose another player.
- **Looks like the game's new UI.** Every player has a P1-P4 picture in their own colour, and tags show who is playing, who has no controller and who you are.
- **The first controller is player 1's.** It works in the menus and in the world as in the game. To use it for another player, press the red controller button in the pause menu (or the one in the Split screen menu): it then waits for Start to choose who plays with it. When you leave the world it goes back to player 1, so it works in the main menu again.
- **One controller per player.** A controller that reconnects can pick up the player who lost theirs. A player whose controller stays disconnected for 20 seconds leaves; the game's "Controller lost connection" prompt counts down the seconds.
- **In your language.** The menus follow the game's language: English, Greek, Chinese (simplified and traditional), Japanese, Korean, German, French, Spanish, Portuguese, Russian, Ukrainian, Italian, Polish and Turkish.
- **Every player with their own Microsoft account.** Players 2-4 can sign in with their own account from the player menu and play as themselves: their own gamertag, their own character in the world (inventory and progress), as if they joined from another device. The 4 local players stay available next to the accounts.
- **Each game instance with its own account, apart from the Xbox app.** With `"ownAccount": true`, player 1 signs in with an account that belongs to this game instance only. The Xbox app's account is not used or changed, so every LeviLauncher instance can run with a different account at the same time.
- **Made to survive updates.** The mod finds the places it needs by the shape of the game code, not by fixed addresses, so a new game version normally needs only a rebuild against the matching LeviLamina.

## Screenshots

**A new controller chooses who plays.** The screen splits, and the new player's part stays black with this menu until you pick someone (it closes by itself after 10 seconds): sign in with Xbox, one of the Microsoft accounts this PC remembers, or a local player:

![Choose your player](docs/menu-choose.webp)

**The Split screen menu**, from the pause menu: the layout, the players with their status, the accounts and local players to switch to, removing a player (X). Here player 4 plays as their own account, DragonBorn47180, with its own name and skin:

![Split screen menu](docs/menu-splitscreen.webp)

**The name tag button** in the pause menu opens it:

<p align="center"><img src="docs/menu-pause.png" alt="Pause menu with the Split screen button" width="320"></p>

## Requirements

| | |
|---|---|
| Game | Minecraft Bedrock for Windows (Microsoft Store / Xbox app) **1.26.60** |
| Mod loader | LeviLamina **26.60.5** or a later 26.60 version (client). The easiest way to get it is through [LeviLauncher](https://github.com/LiteLDev/LeviLauncher) |
| Controllers | One per extra player. Xbox, PlayStation, Switch Pro and other gamepads that Windows supports |

## Installation

**Easiest:** in [LeviLauncher](https://github.com/LiteLDev/LeviLauncher), open your instance's **Manage Mods**, press **Import .mcmod** and pick `SplitScreenMod.mcmod` from the [latest release](../../releases/latest).

**By hand:**

1. Install [LeviLauncher](https://github.com/LiteLDev/LeviLauncher) and create a game instance with LeviLamina.
2. Download `SplitScreenMod-client-windows-x64.zip` from the [latest release](../../releases/latest).
3. Extract the zip into a new folder `mods\SplitScreenMod\` inside your instance folder, for example `%LocalAppData%\LeviLauncher\Instances\1.26.60.05\mods\SplitScreenMod\`. The folder must contain `manifest.json`, `SplitScreenMod.dll` and the `resource_packs` folder directly, not inside another folder.
4. Start the game from LeviLauncher.

## How to play

1. Start the game and enter a world (with keyboard and mouse, or a controller).
2. Press start on another controller. The screen splits and that player's part shows a menu: pick who plays with that controller.
3. Repeat for players 3 and 4.
4. In the pause menu, press the name tag button under Save & Quit to change the layout, swap or remove players.

To leave, press the red X next to the player in the Split screen menu, or unplug or switch off that controller: the "Controller lost connection" prompt counts down, and after 20 seconds the player is removed. Plug a controller back in before that to pick up the player again.

## Players with their own account

Players 2-4 can play as a local player of the PC (saved per world, each with their own inventory) or sign in with their own Microsoft account:

1. Press start on a free controller. The **Choose your player** menu appears.
2. Pick **Login with Xbox**. The mod opens its own Microsoft sign-in window (not the Xbox app and not the Windows account picker; if WebView2 isn't installed it shows a code to enter at microsoft.com/link). The account must own Minecraft.
3. The player joins with that account: its gamertag in the corner and in chat, and its own character in the world. An account that plays a world for the first time starts as a new player there.

The mod remembers the accounts signed in this way. Next time they are listed in **Choose your player** and in the **Split screen** menu, right under player 1 and above the local players: pick one to sign in again without the window. The menu always asks, so the same controller can play as an account one time and as a local player the next.

The accounts are saved in `players.txt` next to the mod. It holds sign-in tokens: do not share it. Delete a line (or the whole file) to forget an account.

Not yet supported for account players: the achievements button in the pause menu, and skins bought by that account (the Dressing Room on PC shows player 1's purchases).

## Settings

The mod writes `config.json` next to itself the first time it runs:

```json
{
  "askAccount": false
}
```

- `askAccount`: `true` shows the Windows Xbox sign-in window every time the game starts, so you can pick the account (it must own Minecraft). `false` keeps the Xbox app's account.
- `ownAccount`: `true` signs player 1 in with a Microsoft account of this game instance only, not the Xbox app's (which all instances share), so each LeviLauncher instance can have its own account. Without a saved account the game starts signed out: press **Sign In** in the main menu to open a Microsoft sign-in window inside the game (or, if WebView2 isn't installed, a code to enter at microsoft.com/link). The account is saved in `account.json` next to the mod (it holds a sign-in token: do not share it; delete the file to sign in with another account). The game then uses that account's Xbox id, gamertag and tokens for Realms, friends, PlayFab and the profile; the Xbox app's account is not touched.

To change the account while the game runs, outside a world: Settings > Profile > **Sign out** (or **Switch accounts**). The mod shows these buttons, which the game hides on Windows, and the Windows sign-in window appears when the game signs in again.

## Troubleshooting

The mod writes a log to `mods\SplitScreenMod\splitscreen.log`; the run before is kept as `splitscreen.prev.log`, so after a crash attach that one. If controllers go to the wrong player, press **F9** in the game first: it writes which controller belongs to which player into the log. Please attach the log when you [report a problem](../../issues/new/choose).

## Building

You do not need Visual Studio. Every push is built by GitHub Actions; download the build from the Actions tab. To build locally, install [xmake](https://xmake.io) and run:

```
xmake f -a x64 -m release -p windows --target_type=client -y
xmake
```

## Support

I make this mod out of love for the game and the people who play it. For a long time I wanted to play Minecraft with my family on one PC, and Bedrock on Windows never let us, so I built it. The mod is free and will stay free.

Keeping it working takes time: every game update can break it, new versions need testing, and there are always new ideas from players. If the mod brings you and your people together on one screen, a small monthly support on [Patreon](https://www.patreon.com/PantelisKonstantinidis) helps me keep the project going, release new versions and maintain it. Bug reports and ideas on the [issues page](../../issues) help just as much.

## Licence

[GPL-3.0](LICENSE) © SnakyWarrior. This mod is not affiliated with Mojang or Microsoft.

The menu colours and the cross icon come from [Spectrollay-OreUI](https://github.com/Spectrollay-OreUI/OreUI) (MIT, © 2020 Spectrollay). The Ore UI button and radio textures come from [bedrock-core/ui](https://github.com/bedrock-core/ui) (MIT, © 2026 bedrock-core; licence in `resource_packs/SplitScreenUI/textures/ui/ore-styled/`).

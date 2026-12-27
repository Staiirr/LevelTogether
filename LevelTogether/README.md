# LevelTogether

A Geode mod for editing one Geometry Dash level together, live, each in your own copy of the game.
Built for Geometry Dash 2.2091 and Geode 6.1.0 or newer.

## 1. Build the mod (once)

1. Make a free GitHub account and create a new repository.
2. Upload everything in this folder to it, including `.github`. That folder can be hidden:
   on a Mac press Cmd+Shift+. to see it.
3. Open the **Actions** tab and wait for **Build Geode Mod** to turn green.
4. Open that run and download **LevelTogether mod**. Unzip it to get a `.geode` file, which
   covers Windows, Mac, Android and iOS.

## 2. Install it (both of you)

Install Geode from https://geode-sdk.org, then add the `.geode` file from Geode's mod list
in the game (or drop it into the `geode/mods` folder) and restart. Use the same file on both sides.

## 3. Run a server (one of you)

The two games meet on a small server. Pick one:

**Free online server.** Sign up at https://render.com, choose New > Blueprint and pick your
repository. You get an address like `https://level-together-xxxx.onrender.com`. It goes to sleep
when unused, so the first connection can take about a minute.

**Your own PC.** Install [Node.js](https://nodejs.org), then open `server/start-windows.bat`
(or run `node server/server.js`).
- Same Wi-Fi: use the address it prints, like `http://192.168.1.5:8765`.
- Different houses: install [cloudflared](https://developers.cloudflare.com/tunnel/get-started/quick-tunnels/),
  run `cloudflared tunnel --url http://localhost:8765`, and both use the `trycloudflare.com`
  address it prints. The address changes each time.

## 4. Edit together

- **Host:** open the level in the editor, pause, press **Collab**, enter the server address, press
  **Host**. The room code is copied for you.
- **Friend:** go to your created levels, press **Join Collab**, enter the same address and the code.
- Press **Collab** in the pause menu again to see who's there, jump to them, or leave.

## Good to know

- **Make a copy of your level first.** This is a new mod that edits levels.
- Synced live: objects and everything about them, color channels, the song choice and the main level
  settings. Custom songs still have to be downloaded by each of you.
- If you both change the same object at the same moment, the last change wins.
- Changes pause while you playtest and catch up afterwards.
- Everyone has their own copy of the level. **Save before you leave.** Rooms live in the server's
  memory, so they are gone if it restarts, and six hours after everyone leaves.
- Leaving the editor, including "Save and Play", leaves the collab. Joining again makes a new copy
  from the room.
- Undo skips objects your friend has since changed.
- Anyone with the address and code can edit, so only give them to people you trust.
- The code was written by an AI. Geode allows that for personal use but does not accept such mods
  on its public mod list.

## For tinkering

- `src/SyncCore.hpp` conflict rules, `src/Session.cpp` the live link to the editor,
  `src/main.cpp` buttons and popups, `server/server.js` the server.
- Tests: `node server/test.js`, and
  `c++ -std=c++20 -Isrc tests/sync_test.cpp -o sync_test && ./sync_test`.

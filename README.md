# PhoenixCord

![](https://img.shields.io/badge/version-1.1.1-d64933?style=for-the-badge&labelColor=282828)
[![GitLab Mirror](https://img.shields.io/static/v1?style=for-the-badge&label=GitLab%20Mirror&message=gitlab.com/lolspeediboi/Phoenix-Cord&color=fc6d26&logo=gitlab&logoColor=white&labelColor=282828)](https://gitlab.com/lolspeediboi/Phoenix-Cord)

The plugin loader for the native Phoenix desktop client (intentionally identical to VenCord so that VenCord users can easily adapt)

<p align="center"><img src="installer/res/logo.png" width="128" alt="PhoenixCord logo"></p>

GitLab isn't updated anymore

## Features

-   Easy to install: one installer, pick your client, click Install
-   Runs inside the native Phoenix client itself, with no Electron or browser layer underneath
-   Built-in settings: a PhoenixCord section in the client's own settings, or press **Ctrl+Shift+P**
-   Fast startup: hooks go live within moments of the client starting
-   Fully reversible: uninstalling puts the original client back, byte for byte
-   Privacy friendly: no telemetry, and everything PhoenixCord stores stays on your PC

## Plugins

| Plugin | What it does |
| --- | --- |
| **MessageLogger** | Keeps deleted messages on screen in red and shows earlier versions of edited messages in grey. Right-click a logged message for **Remove Message History**. |
| **WhoReacted** | Shows the avatars of the people who reacted inside each reaction pill, updated live. |
| **MoreQuickReactions** | Raises the number of reactions in the quick-react hover menu (0 to 42). |
| **PlatformIndicators** | Shows which devices a user is online from (desktop, mobile, web) next to their name. |
| **ServerInfo** | Adds **Server Info** to a server's right-click menu: owner, dates, vanity link, boosts, channel and role counts, and which of your friends, blocked and ignored users are in it. |

All plugins are ports of the Vencord plugins of the same names.

## Installing / Uninstalling

Download `PhoenixCordInstaller.exe` from the [latest release](https://github.com/SpeediBoiWasTaken/PhoenixCord/releases/latest), run it, pick your Phoenix install and click **Install**.

To remove PhoenixCord, run the installer again and click **Uninstall**. When the client updates itself, run the installer again to bring PhoenixCord back.

<details>
<summary>Windows says "Windows protected your PC" or my antivirus flags the installer</summary>

The installer is not code-signed. A code-signing certificate costs money every year, so, like many small open-source projects, PhoenixCord doesn't have one. Windows SmartScreen therefore shows a warning for any unsigned download that few people have run yet. To continue, click **More info**, then **Run anyway**.

Some antivirus programs may also flag PhoenixCord, because it changes the client's executable and loads a DLL into it. That is how every client mod of this kind works, but it can look suspicious to automated scanners. All of PhoenixCord's source code is in this repository, so you can check exactly what it does. Only download the installer from this repository's [releases page](https://github.com/SpeediBoiWasTaken/PhoenixCord/releases); a copy from anywhere else could have been tampered with.

</details>

<details>
<summary>How it works</summary>

The installer keeps a backup of the client's executable and adds one import to it, `phoenixcord.dll`, which it places in the same folder. Windows then loads PhoenixCord each time the client starts. PhoenixCord finds the functions it needs by byte signatures, hooks the client's event handling, text drawing and menus, and adds its settings to the client's settings screen.

PhoenixCord's settings and log are kept in `%APPDATA%\PhoenixCord`.

</details>

## Disclaimer

Discord is a trademark of Discord Inc. and is mentioned here only to describe what this project works with. PhoenixCord is not affiliated with or endorsed by Discord Inc.

<details>
<summary>Using PhoenixCord violates Discord's terms of service</summary>

Modifying the client is against Discord's Terms of Service. In practice, people are not known to be banned just for using a client mod, but there is no guarantee.

If losing your account would be a serious problem for you, don't use any client mods, PhoenixCord included. Also avoid posting screenshots that show PhoenixCord in servers where that could get you banned.

</details>

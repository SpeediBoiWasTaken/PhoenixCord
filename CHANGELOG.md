# Changelog

## v1.1.1

- The slash command menu is much faster. Phoenix rebuilt and copied every available command, often thousands, on each keystroke. PhoenixCord now builds the list once and reuses it while you type, refreshing it after a short pause or when you switch channels.

## v1.1.0

### New plugins

- **PlatformIndicators**: shows which devices a user is online from (desktop, mobile, web) next to their name, with icons that follow their status colour. Port of the Vencord plugin of the same name.
- **ServerInfo**: adds **Server Info** to the server's right-click menu. It opens a pop-up in the style of Vencord's ServerInfo, coloured to match your client theme, with four tabs:
  - **Server Info**: owner, creation date, join date, vanity link, preferred locale, verification level, boosts, and channel and role counts.
  - **Friends**, **Blocked Users** and **Ignored Users**: the people in each list who are members of that server.

  Clicking the owner or anyone in a list opens their profile. Clicking the vanity link opens the server's invite. The pop-up closes with the X, Esc, or a click outside it.

  ServerInfo reads server details from the client's local cache. Missing members and owner names are requested through the client's own gateway connection, the same way Vencord does it, and the pop-up fills them in as they arrive.

### MessageLogger

- **Remove Message History** now also works on edited messages. It clears the grey edit history and leaves the current text.
- Deleting your own messages keeps them on screen only when **Log Deletes** is on and **Ignore Self** is off.
- Your account is now detected from the client's data folder, so **Ignore Self** works before the login event arrives.
- Grey edit-history lines no longer leave a gap where the hidden marker used to be.

### WhoReacted

- Reactor avatars now update live as people add and remove reactions, including your own.
- Removing all reactions from a message clears its avatars straight away.

### Core

- Startup is faster. Code locations found by the byte-signature search are saved to `pattern_cache.txt` and reused on later starts. The cache rebuilds itself automatically when the client updates.
- All hooks now go live together in one step, and the log records how long startup took.
- The gateway hook now also passes reaction, presence, server, channel, role, relationship and member events to plugins.
- The settings screen's **Restart Now** bar has spacing below it.

### Installer

- New PhoenixCord logo and icon.
- The `patcher/` folder is now `installer/`.
- Each install in the list shows a badge:
  - **Installed** greys out **Install**.
  - **Update available** turns the button into **Update**, which swaps in the new build only.
- The install you are running from is marked **(current)**.
- Text uses the gg sans font when it is installed.
- The link points to the GitHub repository.

### Project

- The README has been rewritten, with a features list, a plugin table and a disclaimer.

## v1.0.0

- First release: the MessageLogger, WhoReacted and MoreQuickReactions plugins, native settings inside the client (also opened with **Ctrl+Shift+P**), and the installer.

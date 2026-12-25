# Argon Browser

![Windows 10/11](https://img.shields.io/badge/Windows-10%20%7C%2011-0078D4?logo=windows&logoColor=white)
[![Engine: Firefox](https://img.shields.io/badge/Engine-Firefox%20(latest%20release)-FF7139?logo=firefoxbrowser&logoColor=white)](https://www.mozilla.org/firefox/)
![Launcher: C++](https://img.shields.io/badge/Launcher-C%2B%2B%20(MSVC)-00599C?logo=cplusplus&logoColor=white)
[![uBlock Origin built in](https://img.shields.io/badge/uBlock%20Origin-built%20in-800000)](https://github.com/gorhill/uBlock)
![Telemetry: off](https://img.shields.io/badge/Telemetry-off-2E7D32)
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)

**A fast, private, frosted-glass browser built on Firefox. Element 18: inert to trackers.**

Argon takes the official Firefox release and gives it a different body: the whole window is
clear Windows 11 glass, uBlock Origin is built in and locked on, background services and
telemetry are switched off, and unused tabs fade away and sleep on their own. It never
edits Firefox's own files, so Firefox's updater keeps the engine patched and Argon survives
every update.

> **Built with AI assistance.** This project was "vibecoded": designed, implemented and
> documented through an iterative conversation with Claude. It is a real, tested browser
> build, but it is also an experiment in what can be built that way, so read the code with
> that in mind, and please open an issue if you find something odd.

## Features

- **uBlock Origin built in.** Bundled for an instant offline first run, locked on by policy,
  enabled in private windows, with its button pinned to the toolbar.
- **Frosted glass everywhere.** Clear, colourless Windows 11 acrylic across the whole window
  frame, with only a thin smoke tint. Tabs, the address bar and buttons are lighter panes
  with a bright top edge, like real glass. Menus, panels and tooltips (main menu, downloads,
  extensions, site info, tab previews, the address bar's *Search with* menu) use Windows
  acrylic, and Firefox's violet accent becomes Argon's icy white. Websites stay opaque so
  they stay readable.
- **A start page made of glass.** The Argon logo, a small clock, search with a menu of
  engines (DuckDuckGo, Google, Brave, Startpage) and shortcuts shown as each site's real
  icon. The page has no background of its own: its tab is see-through, so the window's
  glass is the background. The search bar and buttons are liquid glass, with bright rims, a
  highlight that follows the pointer and a springy press. Press `/` to search.
- **Instant new tabs.** The start page is kept loaded in the background, the way Firefox
  keeps its own new tab page, so a new tab shows it at once (about 50 ms).
- **Half-life tabs.** Tabs you haven't looked at fade in three steps, then sleep to free
  memory. Click to wake them.
- **Light on resources.** Fewer background processes than stock Firefox, no hidden new-tab
  feeds, no default-browser agent and no background AI models (see the table below).
- **Faster networking.** More parallel connections, no request pacing, a 10,000-entry DNS
  cache and longer DNS and TLS caches.
- **Argon's own loading animation.** An electron orbits its nucleus in the tab's icon spot
  (slow and dim while connecting, fast and bright once data arrives), a glint of light
  crosses the tab's glass, and a last sheen marks the page as done.
- **Argon's own look.** Argon's logo replaces Firefox's in the window, taskbar, About
  dialog, Settings, private windows and panels. The fox mascot is gone and the interface
  says *Argon*.
- **Its own installer.** A glass setup wizard that installs without administrator rights and
  can bring your data over from another browser, Firefox and Chromium forks included.
- **Self-contained.** Everything, profile included, lives in Argon's own folder, separate
  from any installed Firefox.

All settings are defaults, not locks: change anything in Settings or `about:config`.

## Argon vs. stock Firefox

| | Firefox defaults | Argon |
|---|---|---|
| Spare page processes kept waiting | 3 | 1 |
| Processes per site | up to 4 | 1 |
| 6 tabs on 2 sites (measured) | 11 processes, ~960 MB | 7 processes, ~750 MB |
| New-tab background feeds (weather, stories, sponsored tiles) | on | off |
| Default-browser agent | on | off |
| Background AI models (smart tab groups, link previews, chatbot) | on | off, re-enable in Settings > AI controls |
| Telemetry, studies, sponsored content | on | off |
| Unused tabs | stay in memory | sleep after 30 minutes (Half-life) |
| Tracking protection | standard | strict |
| Default search | Google | DuckDuckGo |

## Requirements

- **Windows 10 or 11.** The glass needs Windows 11; on Windows 10 the frame is solid dark
  grey.

## Install

Download **`ArgonSetup.exe`** from the
[Releases](https://github.com/larpingpalma/argon-browser/releases/latest) page and run it. It
installs Argon for the current user in `%LOCALAPPDATA%\Programs\Argon` (you can pick another
folder) and adds it to the Start menu, Apps & features and, if you like, Default apps.

The file is not signed, so Windows SmartScreen may warn you on the first start. Choose
**More info > Run anyway** if you trust the source.

To update Argon itself, run a newer `ArgonSetup.exe`; your data stays. The Firefox engine
updates on its own. To remove Argon, use Apps & features. Your browsing data is kept unless
you turn on **Also delete my browsing data**.

### Bring your data along

Setup can also bring over your bookmarks, history, passwords, autofill, payment cards and
cookies. It finds the browsers on your PC, forks included, and shows how much each one holds:

- **Firefox and its forks** (Zen, LibreWolf, Waterfox, Floorp and others): Setup copies the
  data while it installs, once that browser is closed. If Argon already has data of the same
  kind, the old files are kept in `data\profile-backup`. Payment cards come over from Firefox
  only; forks keep them locked to themselves.
- **Chromium browsers** (Chrome, Edge, Brave, Opera, Vivaldi, Arc and others): Argon imports
  the data the first time it opens and tells you what came over. Close the other browser
  first. Chrome and Edge lock payment cards, and newer passwords and cookies, to themselves;
  no other browser can read those.

Everything stays on your PC.

## Settings worth knowing

| Setting (`about:config`) | Default | What it does |
|---|---|---|
| `argon.halflife.minutes` | `30` | Minutes until an unused tab sleeps. `0` turns Half-life off. |
| `argon.glass.popups` | `true` | Acrylic menus, panels and tooltips. Set to `false` if panels ever look wrong. |

Half-life never puts to sleep pinned tabs, tabs playing audio, picture-in-picture, or tabs
sharing a camera, microphone or screen.

Argon removes Firefox's sidebar, account and tab-search buttons once, on the first start.
Put any of them back with right-click on the toolbar > **Customize Toolbar**.

## How it works

Argon never edits Firefox's own files, so Firefox's updates can't break it:

- **`argon.cfg`** runs at startup through Firefox's autoconfig. It sets the engine
  preferences, loads the Argon interface (`argon.css`), lays Argon's name and logos over
  Firefox's, sets up the start page and Half-life tabs, and keeps the start page preloaded.
- **`policies.json`** installs uBlock Origin and turns off telemetry and studies. This is
  why Settings shows *"Your browser is being managed by your organization"*.
- **`Argon.exe`** puts the Argon icon and name on `core\firefox.exe` and
  `core\private_browsing.exe` (so the taskbar shows Argon) and keeps Mozilla's originals as
  `*.exe.mozilla`. After a Firefox update it does this again on the next start. This
  removes Mozilla's signature from those two files. If a branded file ever fails to start,
  Argon.exe restores the originals, starts Firefox's own file and writes
  `core\argon-unbranded` so it stops trying; delete that file to try again.
- **One profile.** `Argon.exe`, the taskbar menu and links from other apps all open the same
  Argon profile. Firefox's own shortcuts would skip `Argon.exe` and open a second, empty
  profile, so Argon stops Firefox from creating them and hides its icon picker, which makes
  the same kind. Setup removes any that an older Argon left behind.

Firefox is still named where it matters: the About dialog's trademark line, Mozilla
account, the identity the browser sends to websites (so sites keep working) and
troubleshooting pages.

## Project layout

```text
.
├── LICENSE                          GNU General Public License v3.0
└── src/
    ├── branding/make-icon.ps1       Draws the Argon logo (.ico and .png, normal and private)
    ├── launcher/argon.cpp, .rc      Argon.exe: native C++ launcher (static CRT)
    ├── setup/                       ArgonSetup.exe: native C++ installer wizard
    │   └── brands/                  Browser icons for the import page
    └── core/                        Copied over the Firefox install
        ├── argon.cfg                Engine prefs and privileged setup
        ├── defaults/pref/autoconfig.js   Loads argon.cfg
        ├── distribution/policies.json    uBlock Origin, telemetry off, tracking protection
        └── argon/
            ├── chrome/argon.css     The Argon interface and frosted built-in pages
            ├── home/index.html      The start page
            ├── branding/            Logo files, wordmark, About dialog style, brand names
            └── l10n/                Brand names for Firefox's translated text
```

## Privacy

- **Telemetry, studies and sponsored content are off**, and tracking protection is set to
  strict (cryptominers, fingerprinters, email trackers). DuckDuckGo is the default search.
- **Shortcut icons** on the start page come from DuckDuckGo's icon service
  (`icons.duckduckgo.com`). Only the site names of your shortcuts, like `github.com`, are
  sent there. Offline, shortcuts show their initial instead.
- **Wallpaper glass.** Settings and the other built-in pages sit on your Windows wallpaper,
  blurred. Argon copies the wallpaper into its profile
  (`data\profile\chrome\argon\wallpaper`) at startup when it changes. It never leaves your
  PC.

## Credits

Argon is built on [Mozilla Firefox](https://www.mozilla.org/firefox/) (MPL 2.0) and bundles
[uBlock Origin](https://github.com/gorhill/uBlock) (GPL-3.0). Both are downloaded unmodified
at build time and keep their own licenses. Firefox and the Firefox logos are trademarks of
the Mozilla Foundation; Argon is not affiliated with or endorsed by Mozilla. The other
browser names and icons on Setup's import page are trademarks of their owners and only show
which browser is which.

## License

Argon's own code is licensed under the **GNU General Public License v3.0**. You may use,
modify and distribute it under the terms of that license; derivative works must also be
released under GPL-3.0. See [LICENSE](LICENSE) for the full text. It does not cover Firefox,
uBlock Origin or the other browsers' icons, which stay under their owners' terms.

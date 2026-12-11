# Argon Browser

A fast, private, frosted-glass browser built on Firefox. Element 18: inert to trackers.

## Build and run

Needs Windows 10/11 and Visual Studio 2022 (Build Tools are enough) with the **Desktop development with C++** workload.

```powershell
.\build.ps1
```

Then start `dist\Argon\Argon.exe`. Use `.\build.ps1 -Shortcut` to also add Argon to the Start menu.

The build downloads the latest official Firefox (it refuses any installer not validly signed by Mozilla) and uBlock Origin from addons.mozilla.org, caches both in `.cache`, compiles the C++ launcher with MSVC, and assembles `dist\Argon`. Re-run it any time to update. Your profile is kept.

## What Argon adds

| | |
|---|---|
| **uBlock Origin built in** | Bundled for an instant offline first run, locked on by policy, enabled in private windows, button pinned to the toolbar. |
| **Frosted glass everywhere** | Clear, colourless Windows 11 acrylic across the whole window frame, with only a thin smoke tint. Tabs, the address bar and buttons are lighter panes with a bright top edge, like real glass. Menus, panels (main menu, downloads, extensions, site info, tab previews, the address bar's "Search with" menu) and tooltips use Windows acrylic; if panels ever look wrong, set `argon.glass.popups` to `false` in `about:config`. Dialogs over a tab or in Settings are frosted too, and Firefox's violet accent is replaced by Argon's icy white everywhere. The built-in pages (Settings, Add-ons, Downloads, Passwords, Protections, Processes, about:config, error pages and others) sit on your own wallpaper, blurred. Websites stay opaque so they stay readable. |
| **Half-life tabs** | Tabs you haven't looked at fade in three steps, then sleep to free memory. Click to wake them. Set the time in `about:config` → `argon.halflife.minutes` (default 30, `0` turns it off). Pinned tabs, tabs playing audio, picture-in-picture and tabs sharing a camera, mic or screen are never put to sleep. |
| **Argon start page** | Minimal: the Argon logo, a small clock, search with a frosted menu of engines (DuckDuckGo, Google, Brave, Startpage), and shortcuts shown as each site's real icon (the name shows on hover). The search bar and buttons are liquid glass: clear, with bright rims, a highlight that follows the pointer, and a springy press. Press `/` to search. The page has no background of its own: its tab is see-through, so the window's frosted glass is the background. Websites stay opaque. It is kept loaded in the background, the way Firefox keeps its own new tab page, so a new tab shows it at once. |
| **Speed, light on resources** | More parallel connections, no request pacing, bigger DNS cache (10,000 entries) and longer DNS/TLS caches, bigger GPU canvas and font caches. Lighter than Firefox in the background: one spare page process waiting instead of three, one process per site instead of four for tabs of the same site (6 tabs on 2 sites: 7 processes and about 750 MB, Firefox 11 and 960 MB), no hidden new-tab feeds (Argon has its own start page), no default-browser agent, no background AI models (turn them back on in Settings > AI controls), no telemetry, studies, sponsored content or nags, and Half-life memory release. Every setting is checked to exist in the bundled Firefox. |
| **Feel** | Springy smooth scrolling, instant fullscreen, and Argon's own loading animation: an electron orbits its nucleus in the tab's icon spot (slow and dim while connecting, fast and bright once data arrives), a glint of light moves across the tab's glass, and one last sheen crosses it when the page is done. |
| **Privacy** | Strict tracking protection (cryptominers, fingerprinters, email trackers), DuckDuckGo as default search, telemetry and studies off. |
| **Argon's own look** | Argon's logo (an electron orbiting a frosted nucleus) replaces Firefox's everywhere: the window, taskbar and Argon.exe icons, the About dialog, Settings, the private window page, the sidebar, panels and the passwords page. Firefox's fox mascot is gone too, and the interface says "Argon". Firefox is still named where it matters: the About dialog's trademark line, Mozilla account, websites (the browser tells sites it is Firefox, so they work), and troubleshooting pages. |
| **Portable** | Everything, profile included, lives in `dist\Argon`. Separate from any installed Firefox. |

All settings are defaults, not locks. Change anything in Settings or `about:config`.

**Shortcut icons** come from DuckDuckGo's icon service (`icons.duckduckgo.com`), so the addresses of your shortcuts (only the site names, like `github.com`) are sent there. Offline, shortcuts show their initial instead.

**Wallpaper glass** (built-in pages) copies your current Windows wallpaper into Argon's profile (`data\profile\chrome\argon\wallpaper`) at startup when it changes. It never leaves your PC.

**Toolbar:** Argon removes Firefox's sidebar, account and tab-search buttons once, on first start. Put any of them back with right-click on the toolbar > Customize Toolbar.

## Layout

```
build.ps1                     builds dist\Argon
src/core/                     copied over the Firefox install
  argon.cfg                   engine prefs + privileged setup (theme, branding, start page,
                              search, wallpaper glass, Half-life tabs)
  defaults/pref/autoconfig.js loads argon.cfg
  distribution/policies.json  uBlock Origin, telemetry off, tracking protection
  argon/chrome/argon.css      the Argon interface and frosted built-in pages
  argon/home/index.html       the start page (resource://argon/home/index.html)
  argon/branding/             logo files, wordmark, About dialog style, brand names
  argon/l10n/                 brand names for Firefox's translated text
src/launcher/argon.cpp, .rc   Argon.exe: native C++ launcher (static CRT, no runtime needed)
src/branding/make-icon.ps1    draws the Argon logo (.ico and .png, normal and private)
```

## Notes

- The blur needs Windows 11. On Windows 10 the frame is solid dark grey.
- Firefox's own updater keeps the engine patched. Argon's files survive updates.
- Settings shows "Your browser is being managed by your organization": that's how Firefox labels the policies Argon uses to lock uBlock Origin on and turn telemetry off.
- Argon never edits Firefox's own files, so updates can't break it. The Firefox name and logos are swapped at startup by `argon.cfg`. `Argon.exe` puts the Argon icon and name on `core\firefox.exe` and `core\private_browsing.exe` (so the taskbar shows Argon) and keeps Mozilla's originals as `*.exe.mozilla`. After a Firefox update it does this again on the next start. This removes Mozilla's signature from those two exes. If a branded exe ever fails to start, Argon.exe restores the originals, starts Firefox's exe and writes `core\argon-unbranded` so it stops trying; delete that file to try again.

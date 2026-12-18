# Theming

## Design
- **Colours are slots.** Each role (`bg`, `text`, `sel_bg`...) is a fixed index in FLTK's colour table. Switching theme changes what the
  slots hold, so every open window recolours without being rebuilt and without keeping several themes in memory.
- **A theme is more than colour.** It also sets corner radius, capital or normal headings, proportional or monospace text, and column lines.
- **One format.** Built-in themes (`src/ui/themes_builtin.cpp`) use the same text format as yours.
- **Light and dark are separate choices.** Each side remembers its own theme. By default feather-fm follows COSMIC's light/dark switch;
  on other desktops "system" means dark.

## Using themes
- Menu > View > Theme..., or Ctrl+Shift+Y: moving through the list previews each theme, Escape restores the old one.
- Ctrl+Shift+L switches between light and dark.

Built in: `blender-dark` (default), `blender-light` (default light), `bloomberg`, `salmon`, `phosphor`, `fjord`, `dusk`, `high-contrast`,
and some borrowed from other desktops and toolkits: `swing-ocean` (Java Swing), `platinum` (Mac OS 8 and 9), `aqua` (early Mac OS X),
`luna` (Windows XP), `win95`, `cde` (Unix CDE), `beos`, `workbench` (Amiga), `tailwind`, `tailwind-night` and `synthwave`.
They ask for the period's font and use a common one when it is not installed.

## Writing one
Save as `~/.config/feather-fm/themes/NAME.theme`. Edits to the theme in use apply on save, provided the folder existed when feather-fm started.

    name=Midnight Desk
    inherit=bloomberg
    bg=#05070d
    accent=#4fc3f7
    accent_bg=#4fc3f7

Anything left out comes from `inherit`, which must be a built-in theme. Lines that are not understood are skipped.

| Key | Values |
|---|---|
| `appearance` | `light` or `dark` |
| `radius` | 0 (square) to 12 |
| `caps`, `mono`, `lines` | `yes` or `no` |
| `font`, `mono_font` | font family names, several separated by commas: the first installed one is used. `ui_font` and `font` in `~/.config/feather-fm/config` override them |
| colours | `#rrggbb` or `#rgb` |

Colours: `bg` `panel` `row_alt` `grid` `outline` `bar` `section`, `text` `dim` `faint` `heading`, `accent` `accent_bg` `accent_fg`, `sel_bg` `sel_fg`
`cursor`, `button` `button_fg` `field` `field_fg` `menu` `menu_fg` `scroll`, `good` `bad`, and by file type `dir` `link` `exec` `archive` `image`
`media` `doc` `code`.

## Checks
`sh tests/ui/build.sh && build/shots/shots --test` verifies that built-in themes are complete and readable (4.5:1 contrast for text).
`build/shots/shots --theme ID OUTDIR` renders screenshots; `--menu` captures a real popup menu.

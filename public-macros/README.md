# Public V-Client macros

This folder is the source for the client's **Скачать в Downloads** catalog.

## Available macro

- **Demo_Controls** — a short universal input-only example: one jump and a brief move to the right. It verifies download, import, and playback in a safe open area. It is not a ZenBlock route or a speedrun.

The catalog accepts the readable `VORT-MACRO-TEXT 1` format. A file starts with:

```
VORT-MACRO-TEXT 1
rate 50
map *
```

Each remaining non-comment line is one frame with seven integer fields:

```
# direction jump hook fire target_x target_y wanted_weapon
```

The client validates every value and converts the text file to the normal V20 `.dmacro` binary when it is imported. Existing native binary V9–V20 `.dmacro` files remain supported.

## Download and import

Open **Macro**, scroll to **Загрузка и вставка макросов**, and press **Скачать пример Demo_Controls**. The file is saved to Windows `Downloads`. Then press **Всунуть макрос** and select the downloaded file to import it into the selected local macro folder (default: `macros/Мои макросы`).

For a real map route, include its map name in the `map` line and ensure its recorded starting point, inputs, and redistribution rights are correct. Use `map *` only for short input-only examples that do not depend on saved coordinates.

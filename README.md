![XFCE Codex Usage Panel Plugin](Untitled.png)

# XFCE Codex Usage Panel Plugin

This adds a normal XFCE panel item named **Codex Usage**. Add or remove it through the XFCE panel item list.

It shows:

- 5-hour Codex usage as a progress bar.
- Weekly Codex usage as a progress bar.
- Banked reset credits as small pills with expiration dates.

The plugin reads `~/.codex/auth.json` by default and uses `tokens.access_token`. In the plugin properties, you can set a different auth file, paste a bearer token, change the base URL, or change the usage refresh interval. Banked reset details are cached and refreshed once per day.

## Build

Install the XFCE, GTK, JSON-GLib, libsoup 3, and pkg-config development packages for your distribution, then run:

```sh
make
sudo make install
xfce4-panel -r
```

Then add **Codex Usage** from the XFCE panel's item list.

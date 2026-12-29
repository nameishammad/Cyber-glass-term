# EDEX-NETMON — EDEX-UI style Network Manager (GTK3 + C)

Yeh ek **hacker/cyberpunk style** network monitor hai, jo **EDEX-UI** se inspire hai.
Neon green terminal look, live upload/download **waveform graph**, aur ek
**right-se-left scroll** hone wala "data stream" panel (jaise packets/hex data
matrix style flow ho rahi ho).

## Features
- 🟢 EDEX-UI jaisa dark background + neon green (#06ff57) monospace theme
- 📈 Live throughput waveform (green = download, cyan = upload)
- 🖥️ Right-to-left scrolling fake "packet stream" (hacking look)
- 📊 Live interface table (`/proc/net/dev` se real RX/TX data)
- 🕒 Live system clock

## Requirements
Linux system jis par GTK3 dev libraries installed hain:

```bash
# Debian / Ubuntu
sudo apt-get update
sudo apt-get install libgtk-3-dev build-essential pkg-config

# Fedora
sudo dnf install gtk3-devel gcc pkgconf-pkg-config

# Arch
sudo pacman -S gtk3 base-devel pkgconf
```

## Build & Run

```bash
make
./edex-netmon
```

Ya seedha gcc se:

```bash
gcc main.c -o edex-netmon `pkg-config --cflags --libs gtk+-3.0` -lm
./edex-netmon
```

## Customize karne ke liye (aasan spots)

Sab configuration `main.c` ke top par `#define` mein hain:

| Setting | Kya control karta hai |
|---|---|
| `TIMER_MS` | animation speed (kam value = zyada smooth/fast) |
| `LAYER_SPEED` | data stream kitni tezi se right-se-left move kare |
| `SPAWN_EVERY_N` | naye "packet lines" kitni jaldi appear hon |
| `HISTORY_LEN` | waveform graph ki history length |
| `COL_GREEN_*` / `COL_CYAN_*` | color theme (RGB 0.0–1.0 range) |
| `SAMPLE_WORDS[]` | scrolling stream mein dikhne wale fake terms |

Agar aap real font chahte hain jaise EDEX-UI use karta hai (Terminess/Fira Code),
to `main.c` mein `cairo_select_font_face(cr, "Monospace", ...)` line dhoondh
kar font ka naam apne installed font se replace kar dein, e.g. `"Fira Code"`.

## Note
Yeh code is sandbox environment mein compile-test nahi ho saka kyunke yahan
GTK3 dev libraries aur internet access disabled hai. Code manually carefully
likha aur review kiya gaya hai — apni machine par `make` chalate waqt agar
koi chhota compile error aaye (rare, e.g. glib version difference), mujhe
error message bhej dein, main turant fix kar dunga.

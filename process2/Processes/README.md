# NEXUS MONITOR

Ek GTK3 (C language) desktop app jo aapke system ke **live running processes**
ko **neo-glass cyber security dashboard** vibe mein dikhata hai — frosted
glass cards, neon cyan/purple glow, gradient-mesh background, edex-ui jaisa
feel lekin modern glassmorphic touch ke saath.

## Features
- Live process list (PID, name, user, state, CPU%, MEM%) — direct `/proc` se parse hota hai, koi extra library nahi.
- Top mein overall CPU aur RAM usage ke neon progress bars, live clock aur uptime.
- Search box — name ya PID se instantly filter karo.
- `TERMINATE` button — selected process ko SIGTERM bhej deta hai.
- Har 1.5 second mein auto-refresh.
- Poora look CSS (`style.css`) se control hota hai — glow, scanline-grid background, monospace font.

## Requirements
Yeh sirf **Linux** par chalega (kyunki `/proc` filesystem use karta hai).

Install GTK3 dev headers pehle (agar already nahi hain):

```bash
# Debian/Ubuntu
sudo apt update
sudo apt install libgtk-3-dev build-essential

# Fedora
sudo dnf install gtk3-devel gcc make

# Arch
sudo pacman -S gtk3 base-devel
```

## Build & Run

```bash
cd cyber-monitor
make
./nexus-monitor
```

Ya seedha:
```bash
make run
```

> Note: `style.css` app ke run-time directory se load hoti hai, isliye
> `nexus-monitor` binary ko usi folder ke andar se run karein jahan
> `style.css` maujood hai.

## Customize
- Colors: `style.css` ke top par `@define-color` values change karo
  (`neon-green`, `neon-cyan`, `danger-red` waghera).
- Refresh speed: `main.c` mein `g_timeout_add(1500, ...)` ki value (milliseconds) badlo.
- Font: `style.css` mein `font-family` list ko apni pasand ke monospace font se replace karo
  (Fira Code / JetBrains Mono recommended, agar system mein installed ho).

## Kya root privileges chahiye?
Normal user ke saare apne processes dikh jayenge. Doosre users ke processes
kabhi kabhi permission error dega (`/proc/<pid>/status` read na ho paye) —
yeh app aise cases ko silently skip kar deta hai. Agar sab kuch dekhna ho to
`sudo ./nexus-monitor` se chalao.

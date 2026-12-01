<p align="center"><img src="docs/icon.png" width="128" alt=""></p>

# Final Fantasy Resonance port for Retroid Pocket 5 & Flip 2 (with touch controls for POCO X3 Pro)

**Made for the Adreno 650, with a conservative profile for the Adreno 640.** A native Android port of the console version of
**Final Fantasy Resonance**, built for the **Retroid Pocket 5** and the **Retroid Pocket Flip 2** (Snapdragon 865) and with a
lower-end profile for the **POCO X3 Pro 6/128** (Snapdragon 860), from **your own copy** of the game. The game's own ARM64 code
runs directly on the device's CPU, while this project reimplements the parts of the console it talks to. On phones the game
can also be played with the **on-screen controls**; they disappear as soon as a physical controller is connected.

> **Free, unofficial fan project.** Not affiliated with, endorsed or sponsored by the console maker or
> Square Enix. All trademarks belong to their owners. This repository contains **no game code and no game assets**. To use
> it you need a copy of the game that you bought, with its files extracted on your own console.

## Status

**Version 0.2 — early.** Tested on the Flip 2 from the title screen through the prologue's first street and the
first battle: 30 fps. The game adjusts its own render resolution to the load (between 768×436 and 1024×576 there) and
the image is upscaled to 1080p with AMD FSR 1 when that fits in the frame. It has not been played past the first battle:
later areas may still show problems.

- The first time a material or an effect appears it can show up a few frames late: its shaders are built in the
  background instead of freezing the game. They are cached, so it happens once.
- **TV mode** is in the settings panel but has not been tested with this game: it renders at a higher resolution and may
  not hold 30 fps.
- **On-screen controls** and the POCO X3 Pro profile are new: they are built in, but have not been tested on a phone yet.
- Not tied to one game version: it was prepared with 1.0.1 and other versions are accepted with a notice.

## Why the Retroid Pocket 5 / Flip 2, and the POCO X3 Pro profile

This port was written for one chip, the **Snapdragon 865 with its Adreno 650 GPU**, and tuned to its limits instead of
trying to run everywhere:

- **Run the game, not a whole console.** Translating the full console system costs CPU, GPU and memory this chip does not
  have to spare. Here the game's own ARM64 code runs natively and only what it actually calls (files, threads, input,
  audio, graphics) is reimplemented, so almost the whole device is left for the game.
- **Built around the Adreno 650 and its stock Qualcomm Vulkan driver** (Vulkan 1.1). The graphics layer uses exactly the
  features this driver offers and works around its quirks; for example, GPU shader code that relies on features the
  Adreno 650 only has in compute shaders is rewritten so it renders correctly.
- **A 33 ms budget per frame.** The GPU usually runs at ~587 MHz, so the target is a **locked 30 fps**: the game renders
  at its handheld resolution (around 720p) and AMD FSR 1 upscales it to the 1080p screen. Where a game can get heavier
  than that budget, the internal resolution drops for a moment instead of the frame rate.
- **About 2.7 GB of free memory** out of 8 GB while a game runs. GPU caches have fixed limits so a big area never
  pushes the game out of memory, and translated shaders are stored on the device so each one is only built once.
- **Eight cores, used deliberately.** The game's threads run on the four big Cortex-A77 cores; background work (shader
  building, pipeline compiling) goes to the small Cortex-A55 cores so it does not steal time from the game.

Developed and tested on the **Retroid Pocket Flip 2** (Android 13). The **Retroid Pocket 5** has the same chip, memory and
driver, so it should behave the same. Other Snapdragon 865 / Adreno 650 devices might work but are untested; devices
with other GPUs (other Adreno generations, Mali, PowerVR…) are not supported.

The **POCO X3 Pro 6/128** is detected at start-up (`ro.product.model` / `ro.product.device`) and gets
`NIER_LOW_END=1`: dynamic resolution reacts sooner, full FSR is dropped earlier and the optional frame generation is
reduced. It uses the same **on-screen controls** as any touch-only device. It is a conservative profile, not a promise of
the same frame rate as the Retroid.

## What you need

- **The game files (tested with version 1.0.1; other versions should work too)**, already extracted on your own console, as plain folders:
  - **ExeFS** — the folder with `main`, `main.npdm`, `sdk`, … of the game *with the latest update you have applied*
    (any version of the game is accepted; one it was not tested with shows a notice).
  - **RomFS** — the game's RomFS with the same update applied.

- Enough free space for the game plus about 1 GB for the shader cache and saves (internal storage or SD card).

**Where do the files come from?** From your own copy of the game: if your console runs custom firmware, its homebrew
tools can extract the ExeFS and RomFS for you. The app only reads those plain folders (it doesn't open packaged or
protected files), which keeps it simple, and it will tell you exactly what is missing if a folder isn't usable. Questions
about the app itself are always welcome in the issues; just please don't share or ask for game files there.

## Install and first run

1. Download `resonanceport-vX.Y.Z.apk` from the [latest release](https://github.com/IamWilmar/resonance-recomp/releases/latest) (or build
   it yourself, below) and install it on the device.
2. Copy your extracted game folders to the device, anywhere you like (for example one folder `Resonance` with the ExeFS
   and RomFS folders inside).
3. Open the app, grant *All files access*, browse to that folder with the touch screen or the d-pad and choose
   **Use this folder**. The app checks that the files are this game, a version it can run (ExeFS and RomFS from the same copy) and not encrypted.
4. Press **Start game**. From then on the app starts the game directly; to choose another folder, switch on
   *Change folder* in the settings panel (see below) or open the app twice in a row (within ten seconds).

Saves, the shader cache and `log.txt` are written into that same folder. The first time you visit each place the game
may stutter while its shaders are translated and compiled; they are cached for the next time.

## Controls and the settings panel

- **The face buttons follow the device's controller mode.** In both of the Retroid's modes (Xbox and Retro) every button
  does what the button in that same place does on the game's original console: B at the bottom, A on the right, X on top,
  Y on the left. You can change the mode from the quick settings while the game is running. Any other controller, over
  USB or Bluetooth (a DualSense, for example), is read by position too: its bottom button is B.
- **On-screen controls.** On a phone (or whenever there is no physical controller) a translucent pad appears: two sticks,
  the face buttons, the shoulders, the D-pad and the system menu. The left stick and D-pad are on the left, the right
  stick and face buttons on the right; the rightmost strip stays free for Android's back gesture. The controls vanish as
  soon as a USB/Bluetooth controller is seen and come back when it is disconnected. While the settings panel is open,
  touches go to the panel instead of the game. Create `sin_touch` in the game folder to disable the pad and use touch
  only for the panel. Tap the **M** button at the top right (or press Android's Back key) to open the settings panel.
- **Edit the layout.** *Edit controls* in the settings panel closes the panel and enters the editor. A/B/X/Y and the
  D-pad move as one group (a yellow outline marks each group); the sticks, shoulders, +/- and **M** move individually.
  Drag with one finger to move, or use two fingers to pinch and resize the selected group. Slide both fingers up/down
  together to change that group's opacity, or use the **A-** / **A+** buttons for 10% steps; the green outline shows the
  selected group and its current opacity. The panel also has *Smaller controls* / *Bigger controls* for size and *More
  transparent* / *Less transparent* for all controls, both in 10% steps. The **SAVE** button at the bottom of the editor
  writes the layout to `touch_layout.txt` in the game folder; **RESET** deletes that file and returns to the default
  layout without leaving the editor; **EXIT** closes the editor and returns to the game. Positions are also saved
  automatically when you let go, and the editor redraws from memory while you drag (no SD writes on every movement, so
  moving and pinching stay smooth). The right-edge swipe and the *Edit controls* switch still work as before.
- **Settings panel.** Swipe in from the right edge of the screen (the system's back gesture, the one that shows an arrow)
  and a panel slides out over the game. The FPS counter sits at the top centre; it has a switch (your choice is remembered),
  *More/Less transparent* for all touch controls, *TV mode* and *Change folder*, which brings the folder screen back the next
  time you open the app. The same swipe, a tap outside the panel
  or a few seconds without touching it hide it again.
- **Save report** (settings panel): writes a folder `reports/<date>/` into the game folder with the log, a screenshot of
  the moment you opened the panel, the frame times of the last seconds and basic device information (model, Android
  version, memory). Nothing is sent anywhere. To report a problem, open an
  [issue](https://github.com/IamWilmar/resonance-recomp/issues) and attach those files (look at them first: the log contains the
  names of your folders).
- **Update notices** (settings panel, on by default): about eight seconds after the game starts, the app asks GitHub's
  public API which release is the latest (a single request, without an account; nothing about you or your game is sent).
  If there is a newer one, a banner says so and *Get vX.Y.Z* opens its page; install that APK over this one. Switch it
  off and the app makes no network request at all.

## Options

Creating an empty file (or folder) with one of these names in the game folder changes how the port runs. Most are read
at start-up.

| Name | Effect |
|---|---|
| `modo_tv` | TV mode (the same switch as in the settings panel): the game renders as it does on a TV. Read at start-up. |
| `sin_fps` | Hides the FPS counter (the same switch as in the settings panel). |
| `sin_avisos_version` | Turns the update notices off: no request to GitHub (the same switch as in the settings panel). |
| `con_barras_sistema` | Keeps Android's navigation and status bars on screen. By default the app hides them while the game runs (swipe in from an edge to bring them up for a moment). Read when the game window gets focus. |
| `sin_touch` | Disables the on-screen pad. Touch is then used only for the settings panel (and the system back gesture). Read at start-up. |
| `touch_layout.txt` | Positions, sizes and per-control opacity of the on-screen controls (`touch_layout v3`), written by the *Edit controls* switch. Old `v2` files are still read and become fully opaque. Delete it to go back to the default layout. |
| `botones_xbox`, `botones_retro` | Force the face buttons to be read by position (`botones_xbox`) or by name (`botones_retro`) if a controller comes out swapped. |
| `registro` | Verbose log (line by line) plus a watchdog that prints the game's stack if it hangs. Slower: for debugging. |

## How it works

```
APK
├── SetupActivity (Java)   finds and checks the user's game files, then starts the native activity
└── NativeActivity
    ├── loader             maps main + subsdk* from the ExeFS, applies relocations, links imports,
    │                      patches the few instructions that cannot run on Android (svc, tpidrro_el0, counters)
    └── libnnsdk.so        reimplementation of the console SDK the game imports: nn::os (threads, sync, memory),
        │                  nn::fs (RomFS, saves), nn::hid (controller), audio (AAudio), codecs, …
        └── nvn/           the NVN graphics API on top of Vulkan; the game's Maxwell shaders are translated to
                           SPIR-V with Eden's shader recompiler, then cached
```

The SDK and NVN layers were written from scratch by observing what the game calls and with which values (there are no
official SDK headers or code in this repository); comments next to each deduced value give the evidence. Code comments
are mostly in Spanish.

## Building

Requirements (macOS or Linux): Android SDK with **NDK 28.2.13676358**, build-tools 35.0.0 and platform android-33; a JDK
(17 or newer); CMake ≥ 3.22; Python 3; git, curl and zip.

```bash
tools/setup.sh       # once: fetches the pinned third-party sources (Eden's shader recompiler, sirit, fmt, Boost…)
tools/build_apk.sh   # builds build/resonanceport.apk
adb install -r build/resonanceport.apk
```

`ANDROID_HOME` selects the SDK (default `~/Library/Android/sdk`). The APK is signed with the Android debug key unless you
pass `KEYSTORE=… KS_PASS=…`. For development, `tools/apk.sh` builds, installs, starts the game on the device connected by
adb and prints its log. The Python scripts in `tools/` are analysis helpers that work on your own extracted files in
`work/` (ignored by git).

GitHub Actions builds the same APK on every push to `main` and on pull requests: **Actions → build apk → latest run**.
The `resonanceport-<commit>` artifact contains the APK and its SHA-256. Tagged `v*` builds use `release.yml` to publish
a signed release; old **build** artifacts are kept for 14 days. Third-party sources are cached between runs.

## Support

Everything here is free and stays free: every build is public and the same for everyone, and donations do not unlock
anything. If this port saved you a weekend and you want to say thanks, you can buy me a coffee at
[ko-fi.com/iamwilmar](https://ko-fi.com/iamwilmar). It helps me keep working on these ports. Thank you!

## License

GPL-3.0-or-later (see [LICENSE](LICENSE)), because it builds on Eden's shader recompiler (GPL-3.0-or-later). Third-party
components and their licenses are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

---

## En español

Port nativo para Android de la versión de consola de **Final Fantasy Resonance**. El código ARM64 del juego corre directo en la
CPU y este proyecto reimplementa el SDK de la consola y la API gráfica NVN sobre Vulkan.

- **Necesitas tu propia copia del juego**, probado con la 1.0.1 (otras versiones deberían funcionar), con el ExeFS y la RomFS ya extraídos en tu consola, como
  carpetas normales. Salen de tu propia copia: si tu consola tiene firmware modificado, sus herramientas homebrew los
  extraen. La app solo lee esas carpetas y te dice qué falta si algo no está. Este repositorio no tiene código ni
  archivos del juego.
- Descarga la APK de [Releases](https://github.com/IamWilmar/resonance-recomp/releases/latest) e instálala. Copia esas carpetas al
  dispositivo, abre la app, dale el permiso de archivos, elige la carpeta y pulsa *Iniciar juego*.
  Las partidas y la caché de shaders se guardan en esa misma carpeta.
- Hecho para la Retroid Pocket 5 y la Retroid Pocket Flip 2 (Snapdragon 865, Adreno 650): todo está ajustado a ese chip y
  a sus límites (30 fps fijos con presupuesto de 33 ms por frame, ~2,7 GB de memoria libre, núcleos grandes para el juego).
  Probado en la Flip 2. El POCO X3 Pro 6/128 se detecta solo y entra en un perfil más conservador (baja antes la
  resolución y quita antes el FSR completo y el frame generado); es una ayuda, no la misma fluidez que la Retroid.
- Los botones quedan donde están en la consola original del juego en los dos modos del mando de la Retroid (Xbox y
  Retro), y cualquier otro mando, por USB o Bluetooth, se lee por posición. Sin mando conectado aparecen unos controles
  táctiles semitransparentes (dos sticks, cruceta, botones, hombros y menú); se esconden en cuanto se conecta un mando y vuelven al
  desconectarlo. Si creas un archivo `sin_touch` en la carpeta del juego, no aparecen. Deslizando un dedo desde el borde
  derecho de la pantalla sale un panel de ajustes, con el contador de FPS arriba en el centro, *Más/Menos transparentes*
  (para todos los controles), el interruptor del modo TV y el de volver.
   También se abre tocando el botón **M** arriba a la derecha o con la tecla Atrás de Android.
  a elegir la carpeta. Ese borde queda libre de controles; con el panel abierto, los dedos van al panel, no al juego. Con
  la carpeta ya elegida, la app abre el juego directamente.
- En el panel está *Editar controles*: al activarlo se cierra el panel. A/B/X/Y y la cruceta se mueven como un solo grupo
   (un marco amarillo marca cada grupo); los sticks, los hombros, +/- y **M** se mueven por separado. Arrastra con un dedo
   para mover o usa dos dedos sobre el grupo para cambiar su tamaño; si mueves los dos juntos arriba/abajo cambias su
   opacidad. Tocar sin arrastrar ya no mueve nada: hace falta un desplazamiento de al menos 12 px. El grupo elegido se
   marca en verde con su opacidad; **A-** y **A+** la bajan o suben de 10% en 10%. En el panel, *Controles más pequeños* /
   *Controles más grandes* cambian el tamaño de todos y *Más/Menos transparentes* cambian la opacidad de todos, también
   de 10% en 10%. Abajo del editor están **SAVE** (guarda `touch_layout.txt` en la carpeta del juego),
   **RESET** (borra ese archivo y vuelve a la disposición original sin salir del editor) y **EXIT** (cierra el editor y
   vuelve al juego). También se guarda solo al soltar el dedo; mientras arrastras o pellizcas, el presentador usa la
   configuración en memoria, sin escribir en la SD en cada movimiento (así el editor no va a tirones). Deslizar desde el
   borde derecho y el interruptor *Editar controles* siguen funcionando como antes. Si la disposición quedó rara,
   *Restablecer controles* en el mismo panel hace lo mismo desde fuera del editor.
- En GitHub Actions, el flujo **build apk** compila la APK en cada push a `main` y deja el artefacto
  `resonanceport-<commit>` con la APK y su SHA-256; las etiquetas `v*` publican una release firmada.
- En ese panel también está *Guardar reporte*: el log, una captura del momento en que abriste el panel e información del
  aparato van a `reports/` dentro de la carpeta del juego, sin enviarse a ningún sitio; para avisar de un fallo, abre un
  [issue](https://github.com/IamWilmar/resonance-recomp/issues) y adjúntalos. Y los *avisos de versión* (encendidos de serie): al
  abrir el juego, la app pregunta a la API pública de GitHub cuál es la última release (una sola petición, sin cuenta ni
  datos tuyos) y, si hay una más nueva, lo avisa y *Descargar* abre su página. Apagados, la app no usa la red.
- Proyecto de fans, gratis (las donaciones son opcionales y no desbloquean nada), sin relación con el fabricante de la consola ni
  con Square Enix.
- Si quieres apoyar el trabajo: [ko-fi.com/iamwilmar](https://ko-fi.com/iamwilmar). Es opcional y no desbloquea nada: todas las versiones son gratis e iguales para todos.

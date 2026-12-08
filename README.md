# halo4recomp

Port no oficial de **Halo 4** (Xbox 360) a **Android** por recompilación estática: el código PowerPC del juego
se traduce a C++ y se compila para ARM64, con un renderer Vulkan nativo. No es un emulador. Port de
**Jauidev**, hecho con la herramienta de este repositorio que lleva un juego de Xbox 360 del disco a un APK.
Sigue a [halo3recomp](https://github.com/Jauidev/halo3recomp), el port de Halo 3.

> **No incluye el juego.** El código fuente de este repositorio no lleva nada que salga de él (ni el código
> recompilado, ni sus shaders, ni sus datos): eso se genera desde tu propia copia del disco de Halo 4 para
> Xbox 360. La APK de Releases es el port ya compilado y no lleva los datos del juego (mapas, texturas,
> sonido, vídeos): no arranca sin tu propia ISO o disco extraído.
> Halo y sus marcas pertenecen a Microsoft. Este proyecto no está afiliado a Microsoft ni a Halo Studios
> (343 Industries), ni cuenta con su aprobación. Necesitas una copia legítima del juego.

## Estado

- Se juega a **30 fps** (el límite del propio juego) en una GPU Mali-G615.
- Las pipelines se compilan en segundo plano y la imagen no se para nunca: mientras se prepara la de un
  objeto nuevo, ese objeto se dibuja oscuro un instante. Las pipelines que el port ya conoce se preparan al
  cargar los shaders, se guardan en disco para la siguiente sesión y la compilación que un dibujo espera
  pasa a los núcleos rápidos.
- Los shaders se preparan en varios hilos a la vez y los que no están en la caché se traducen en segundo
  plano, para que la partida no se congele.
- Las texturas de la consola se convierten en la GPU a formatos del móvil (ETC2, EAC y ASTC); las ETC2 y
  EAC se guardan en una caché en disco.
- Controles táctiles y mandos físicos por Bluetooth o USB (Xbox, PlayStation y la mayoría de mandos
  Android), a la vez.
- Launcher propio, con su fondo y sus colores:
  - **Gráficos**: modo **Calidad** o **Rendimiento** (distancia de decorados, efectos y objetos, y sombras
    de objetos).
  - **Contador de FPS**: simple o detallado (tiempo de fotograma, CPU, memoria y temperatura de la batería).
  - **GPU y drivers**: el driver Vulkan del sistema o uno incluido: en Adreno, Mesa Turnip (27.0.0-R2,
    27.0.0-R2 para One UI, Gen8 V39 y 26.0.0 R8); en Mali, Mesa PanVK (FristOneRR v3.7.0 y faux123 v1.1.9,
    experimentales); en Samsung Xclipse, Mesa RADV (experimental). También se importan drivers en `.zip`.
  - Copias de seguridad automáticas de las partidas.

## Instalar en Android

1. Descarga la APK de [Releases](../../releases) (arm64, Android 10 o superior, Vulkan).
2. Instálala y ábrela.
3. En el launcher elige la ISO del juego o la carpeta del disco extraído. También puedes copiar el disco
   extraído a `/sdcard/Android/data/com.xport.halo4/files/game`.

En Adreno, el launcher usa Mesa Turnip si el driver del sistema no sirve; en Samsung Xclipse, Mesa RADV.

## Compilar

Requisitos (Windows): Android NDK 30 (el APK) y NDK 27.2 (las herramientas de PC), Android SDK
(build-tools 36, CMake 3.31), MSVC Build Tools 2022, Python 3 y Git Bash. Todo el código de terceros va
incluido en `third_party/`.

Las herramientas de PC se compilan una vez:

    tools\build-host.bat
    tools\build-xenonrecomp.bat
    tools\xexinfo\build.bat
    tools\build-xenosrecomp.bat
    tools\build-dxc-android.bat

Del disco al APK, con todos los pasos (recompilar, ranura, shaders, prueba de arranque, APK):

    py -3 -I tools/port.py <juego.iso|carpeta del disco> <carpeta de trabajo> halo4 --label "Halo 4"

Ese paso crea las partes de la ranura que salen del disco y que este repositorio no lleva a propósito:
`games/halo4/ppc/` (el código recompilado), `games/halo4/data/shader/` (la caché de shaders) y
`games/halo4/data/pipeline_recipes.bin` (las pipelines de la prueba de arranque).

Con la ranura `games/halo4` ya preparada:

    XPORT_GAME=halo4 bash tools/build-android.sh xportapp
    XPORT_GAME=halo4 bash tools/build-apk.sh

La APK de publicación (sin herramientas de desarrollo y no depurable) sale con `XPORT_RELEASE=1` en las dos
órdenes. La guía completa está en [docs/GUIA.md](docs/GUIA.md).

## Estructura

| Carpeta | Qué hay |
| --- | --- |
| `runtime/` | Runtime: kernel, CPU, audio, launcher |
| `rexglue_glue/`, `xenia_glue/` | Hooks de Direct3D y puente con el renderer |
| `third_party/rexglue/` | ReXGlue SDK y el renderer nativo xnative (de Liberty Recompiled) |
| `games/halo4/` | La ranura del juego: configuración, arreglos, funciones de D3D y el fondo e icono del launcher |
| `tools/` | XPort: del disco al APK (`port.py`), sus utilidades en Python y los scripts de compilación |
| `android/`, `LAUNCHER/` | La app de Android y los recursos del launcher |

## Licencia

[GPL-3.0](LICENSE): el renderer viene de Liberty Recompiled (GPL-3). Cada componente de `third_party/`
conserva su propia licencia. La licencia cubre el código de este repositorio, no el juego.

## Créditos

Port Android: **Jauidev**.

Liberty Recompiled (renderer nativo xnative), ReXGlue SDK, XenonRecomp, XenosRecomp y Unleashed Recompiled
(hedge-dev), Xenia Canary, DirectX Shader Compiler, glslang, smol-v, volk, SMAA, Mesa Turnip (builds de
KIMCHI y StevenMXZ), Mesa PanVK (builds de FristOneRR y faux123, con panvk-kbase-android), Mesa RADV (build
de JimVulkan), libadrenotools, libGPUCounters, FFmpeg, libmspack, Zstandard, Snappy, xxHash,
unordered_dense, O(1) Heap, spdlog, fmt, Dear ImGui, stb_image, Khronos Validation Layers y GFXReconstruct.

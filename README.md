# Nebula WebKit (Windows x64)

**Nebula WebKit** es el motor de navegador basado en **WebKit 2 + JavaScriptCore** para Windows x64 desarrollado para [OrionCE (Orion Community Edition)](https://github.com/DO-FU/orionce).

El repositorio mantiene la receta reproducible del motor: la revisión fijada de WebKit y `vcpkg` en [engine.json](engine.json), los **16 parches** en `patches/`, la capa multimedia y EME/CDM propia en `media/`, los scripts de compilación y exportación de SDK (`build.ps1`, `export-sdk.ps1`) y la batería de pruebas (`test-sdk.ps1`, `test-qa.ps1`, `test-mf.ps1`, `test-angle.ps1`). No almacena el árbol `upstream/` ni binarios compilados.

---

## Arquitectura

```text
┌───────────────────────────────────────────────────────────┐
│  upstream/ (WebKit fijado en engine.json, sin versionar)  │
│  Rev: 1c9d29101ec2ee917fa8509bc72fb28eaf9623e2            │
└────────────────────────────┬──────────────────────────────┘
                             │ build.ps1 aplica patches/0001..0016
                             │ e integra media/* + vcpkg (Skia/WOFF2/AVIF)
                             ▼
┌───────────────────────────────────────────────────────────┐
│  Compilación Ninja + clang-cl (Windows x64)               │
│  WebKit2.dll · WebKitWebProcess · Network · GPUProcess    │
│  ANGLE / DirectComposition · FFmpeg (LGPL) · EME/CDM      │
└────────────────────────────┬──────────────────────────────┘
                             │ export-sdk.ps1 (verificación SHA-256)
                             ▼
┌───────────────────────────────────────────────────────────┐
│  SDK versionado (sdk/NebulaWebKit-0.3.0-dev-<rev>-<ts>)   │
│  Release/bin/ · lib/WebKit2.lib · include/WebKit/         │
│  engine.json (huellas SHA-256 de DLL, media/ y parches)   │
└───────────────────────────────────────────────────────────┘
```

### Configuración fijada (`engine.json`)

- **Versión del motor:** `0.3.0-dev` (exporta `NebulaEngineVersion` conservando la API C de WebKit 2).
- **WebKit upstream:** `1c9d29101ec2ee917fa8509bc72fb28eaf9623e2`
- **vcpkg:** `7d5f3c6241729acbbb7774f54bf687429aaf6492` (`triplet: x64-windows-webkit`)
- **Características habilitadas:** `web`, `skia`, `woff2`, `avif` (y modo `-Streaming` con MSE, FFmpeg, audio y EME).

---

## Qué funciona y limitaciones

### Capacidades implementadas

- **Renderizado WebKit 2 + Skia + ANGLE:** Aceleración por hardware sobre ANGLE / DirectComposition con respaldo a software.
- **Content Worlds y Content Rule Lists:** Mundos aislados para scripts de usuario, respuestas dirigidas a un mundo concreto sin gesto sintético y compilación de listas de bloqueo nativas (`APIContentRuleListStore`).
- **Esquemas URL personalizados:** API C de `WKURLSchemeHandler` habilitada en Windows (probada con `moz-extension://`).
- **Streaming y decodificación híbrida (`-Streaming`):** Media Source Extensions (MSE fMP4), HLS y decodificación FFmpeg para **H.264, HEVC, VP9, AV1, AAC, HE-AAC y Opus** (incluyendo pistas multiplexadas) con respaldo automático a CPU.
- **EME / CDM:** API EME V3 operativa con **ClearKey** y backend **PlayReady** (requiere proveer externamente `Data\CDM\PlayReady`).
- **Pantalla completa y host de procesos:** Integración de fullscreen nativo para hosts Windows y lanzamiento controlado de procesos auxiliares (`WebKitWebProcess`, `WebKitNetworkProcess`, `WebKitGPUProcess`).

### Falencias y limitaciones conocidas

- **DRM Widevine comercial (Netflix / VMP):** Incluye un host CDM pero no distribuye `widevinecdm.dll` ni cuenta con firma VMP de Google; servicios que exigen Widevine comercial devuelven `NotSupportedError`.
- **Selectores cosméticos con Web Components:** Algunos selectores CSS en `ContentRuleList` sobre elementos personalizados pueden no ocultarse por límites del motor de selectores nativo de WebKit.
- **Requisitos de sistema de archivos:** Los parches `0004` y `0005` utilizan enlaces físicos (*hard links*) para acelerar la compilación; el directorio de compilación (`out/`) debe estar en el mismo volumen NTFS que `upstream/`.
- **Solo Windows x64:** El puente multimedia, D3D11/ANGLE y los scripts de compilación están orientados exclusivamente a Windows x64.

---

## Inventario de parches (`patches/`)

Todos los cambios sobre WebKit se conservan como parches de texto ordenados en `patches/` y se aplican automáticamente durante `build.ps1`:

| Parche | Propósito |
| --- | --- |
| `0001-content-worlds.patch` | Habilita las reglas de contenido en el puerto Windows y añade API C para asociar listas de URL y mundos de ejecución a scripts de usuario y canales de mensajes. |
| `0002-mf-presenter.patch` | Mejora el presentador de Media Foundation usando la descripción real de la superficie D3D9 y permitiendo lectura BGRA directa por Skia. |
| `0003-world-replies.patch` | Permite evaluar y responder a un mundo de contenido específico en `WKPage` sin simular un gesto de usuario. |
| `0004-skia-headers.patch` | Optimiza la exposición de cabeceras de Skia usando enlaces físicos en CMake. |
| `0005-copy-generated-headers.patch` | Genera cabeceras de reenvío para JavaScriptCore y WebCore y usa enlaces físicos para reducir copias redundantes en Windows. |
| `0006-curl-rewind.patch` | Corrige el rebobinado de flujos `CurlFormDataStream` en redirecciones y reintentos de solicitudes HTTP en el backend cURL. |
| `0007-nebula-version.patch` | Exporta `NebulaEngineVersion` desde `WebKit2.dll` (`WKView.cpp`) para verificación de versión en tiempo de ejecución. |
| `0008-content-rule-bytes.patch` | Ajusta `APIContentRuleListStore` para manejar correctamente buffers de bytes al compilar/cargar listas de reglas de contenido en Windows. |
| `0009-nebula-streaming.patch` | Habilita `ENABLE_MEDIA_SOURCE` y conecta `MediaPlayer` / `MediaSource` de WebCore con el puente de streaming de Nebula (`media/`). |
| `0010-nebula-host.patch` | Ajusta `ProcessLauncherWin.cpp` para localizar y lanzar procesos auxiliares desde la estructura de despliegue de hosts embebidos (como OrionCE). |
| `0011-nebula-fullscreen.patch` | Conecta las transiciones de pantalla completa entre `WKPage` y `PageClientImpl` en Windows. |
| `0012-nebula-angle.patch` | Integra texturas y superficies ANGLE/D3D11 con `WCScene` y `GraphicsLayerWC` en `WebKitGPUProcess` y `WebKitWebProcess`. |
| `0013-nebula-url-scheme-handler.patch` | Expone la API C de `WKURLSchemeHandler` en `WKContext` para registrar esquemas personalizados (por ejemplo `moz-extension://`) en Windows. |
| `0014-nebula-eme-cdm.patch` | Habilita EME en Windows (`PlatformWin.cmake`, `CDMFactory`) y registra `NebulaCDM` para ClearKey / PlayReady / host CDM. |
| `0015-nebula-audio.patch` | Corrige la ruta de audio en `MediaPlayerPrivateMediaFoundation` para reproducción y sincronización estable. |
| `0016-nebula-upstream-picks.patch` | Backport de 6 commits de WebKit `main` (20 archivos en `Source/WebCore`: `BlobResourceHandleBase`, `DocumentFullscreen`, `Element`, `BaseAudioContext`, `ViewTimeline`, `ScrollingConstraints`, `RenderLayer`/`RenderLayerCompositor`/`RenderLayerBacking`, `BackgroundPainter`, `RenderBox`). |

---

## Capa multimedia y CDM (`media/`)

El directorio `media/` contiene los módulos C++ integrados en las compilaciones `-Streaming`:

- **`NebulaBridge.h` / `NebulaBridge.cpp` / `NebulaWebCore.inc`:** Adaptador entre `MediaPlayer` / `MediaSource` de WebCore y el pipeline multimedia de Nebula.
- **`NebulaFFmpeg.h` / `NebulaDecoder.inc`:** Carga dinámica de FFmpeg (LGPL) y decodificación híbrida de vídeo y audio (H.264, HEVC, VP9, AV1, AAC, HE-AAC, Opus) con respaldo a CPU.
- **`NebulaSourceBuffer.h` / `NebulaVideo.h` / `NebulaFrameClock.h`:** Procesamiento incremental de segmentos MSE/HLS, reloj de fotogramas y entrega de superficies BGRA.
- **`NebulaPresenter.inc` / `NebulaAngle.h` / `NebulaLayer.h` / `NebulaDirectTarget.h`:** Presentador D3D11/ANGLE y pool de superficies para composición con Skia.
- **`NebulaAudio.inc` / `NebulaAudioClient.inc`:** Salida de audio y sincronización A/V en Windows.
- **`NebulaCdm.cpp` / `NebulaCdmBackend.h` / `content_decryption_module.h`:** Implementación EME/CDM (ClearKey, PlayReady y host CDM abierto).

---

## Compilación y exportación del SDK

### Requisitos

- Windows x64 en volumen NTFS (ruta corta recomendada y `core.longpaths=true` en Git).
- **Visual Studio** con C++, **Clang/LLVM (`clang-cl` / `lld-link`)**, **CMake**, **Ninja** y **Windows SDK**.
- **PowerShell**, **Git**, **Perl** (con `JSON::PP`), **Python 3**, **Ruby** y **gperf**.

### Compilar el motor

```powershell
# 1. Descargar WebKit upstream, vcpkg y aplicar parches 0001..0016
.\build.ps1 -Until Prepare

# 2. Verificar que los parches aplicaron limpios
git -C upstream diff --check

# 3. Compilar con streaming habilitado
.\build.ps1 -Streaming -ReuseDependencies -Jobs 4
```

Si `python` o Visual Studio no están en `PATH`, pasa sus rutas explícitas con `-Python "<ruta>\python.exe"` y `-VSRoot "<ruta-vs>"`.

### Exportar SDK

```powershell
.\export-sdk.ps1 -Build .\out\Streaming -Streaming
```

`export-sdk.ps1` verifica los símbolos exportados de `WebKit2.dll`, copia binarios, `WebKit2.lib`, cabeceras C y procesos auxiliares en `sdk/NebulaWebKit-0.3.0-dev-<rev>-<timestamp>`, y genera `engine.json` con los hashes SHA-256 de la DLL, cada módulo de `media/` y los 16 parches.

---

## Pruebas

Ejecuta las pruebas desde **Developer PowerShell x64** (o tras cargar `vcvars64.bat`, necesario para que `cl.exe` encuentre `windows.h` y las bibliotecas del Windows SDK):

```powershell
# Validar mundos de contenido, aislamiento de orígenes y reglas CSS
.\test-sdk.ps1 -SDK .\sdk\NebulaWebKit-0.3.0-dev-<rev>-<timestamp>

# Validar versión, compilación de ContentRuleList, moz-extension://, códecs y EME
.\test-qa.ps1 -SDK .\sdk\NebulaWebKit-0.3.0-dev-<rev>-<timestamp>

# Consultas puntuales de Media Foundation y texturas ANGLE
.\test-mf.ps1
.\test-angle.ps1
```

Para pruebas de streaming sintético local (1080p 30 fps + audio HLS/MSE):

```powershell
python tests\streaming.py C:\ruta\ffmpeg.exe
```

---

## Licencias y avisos de terceros

Nebula WebKit **no** utiliza licencia Creative Commons BY-NC-SA ni añade restricciones no comerciales. Conserva estrictamente las licencias originales de WebKit y de sus componentes:

- **WebKit y parches de Nebula (`patches/`, `media/`, scripts):** Distribuidos bajo las licencias originales de WebKit (**LGPL-2.1** y **BSD**; copias en `licenses/WebKit/`). Al redistribuir binarios debe proveerse el código fuente correspondiente de WebKit junto con los parches y avisos de copyright.
- **FFmpeg (compilaciones `-Streaming`):** Distribuido bajo **LGPL** (ver `licenses/FFmpeg-LICENSE.txt`).
- **Componentes de terceros:** Skia, ANGLE, ICU, libcurl, LibreSSL y demás dependencias mantienen sus propias licencias. Consulta [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) para el detalle completo.

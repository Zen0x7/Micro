# micro — Orden General

Librería C++23 publicada como `libmicro` (se enlaza con `-lmicro`).

## Estructura

- `CMakeLists.txt` — fuente única de versión (`project(micro VERSION x.y.z)`).
- `include/micro/` — headers públicos.
  - `micro.hpp` — umbrella para consumidores.
  - `src.hpp` — umbrella para compilar la librería.
  - `version.hpp` — **generado** desde `version.hpp.in`; no editar a mano.
- `src/micro.cpp` — implementación.
- `.github/workflows/ci.yml` — CI.

## Construir

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
cmake --install build --prefix /tmp/micro-install
```

## Reglas

- La versión vive solo en `CMakeLists.txt`. `MICRO_MAJOR/MINOR/PATCH` se generan a partir de ahí.
- No editar `version.hpp` generado; editar `version.hpp.in`.
- No renombrar el target `micro` ni el alias `micro::micro`.
- Un agente por archivo: no dos agentes editan el mismo archivo a la vez.
- Cambios de código con la herramienta de edición, no con scripts.
- No lanzar procesos en background.
- No commitear ni pushear sin instrucción explícita.
- Este documento es público: no incluir datos internos, credenciales ni conversaciones privadas.

## Roles

- El agente principal coordina y orquesta; delega trabajo específico a subagentes sobre archivos distintos.
- Los subagentes leen este archivo antes de tocar nada y reportan al coordinador.

## Licencia

- Licencia: AGPL-3.0-only (GNU Affero General Public License v3.0 only).
- Texto completo en `LICENSE`.
- Todo archivo de código/configuración lleva como primera línea `SPDX-License-Identifier: AGPL-3.0-only`
  (C++/headers: `// ...`; CMake/YAML/gitignore: `# ...`).
# cerver — Roadmap de la línea 3.0 (`labs`)

> El plan de trabajo de la línea de cerver con código 100 % propio: el JSON, el JWT, el parser HTTP, la arquitectura
> de I/O sobre io_uring, la API de aplicación, deflate, HTTP/2, TLS y WebSocket, escritos y medidos para ganarle a las
> mejores implementaciones que hay hoy.
>
> | | |
> |---|---|
> | **Fecha** | 2026-11-13 (L0, el plan de la línea) |
> | **Rama base** | `nightly` en la 2.1b-13 (`b8217b7b`); `labs-beta` desde `nightly-beta` en el tag `2.1b-13` (`a6f32f14`) |
> | **Ramas** | `labs` (desarrollo) y `labs-beta` (las betas 3.0b-N) |
> | **Estado** | L0 a L0.4 hechas (de la 3.0b-1 a la 3.0b-5); L1, el JSON propio, hecha en dos betas: la 3.0b-6 (el módulo, §4.1) y la 3.0b-7 (HTTP sobre él, Jansson fuera de la API); L2, el JWT propio, hecha en la 3.0b-8 (§4.2, libjwt y Jansson borrados); L3, el parser HTTP/1.1 propio, hecha en la 3.0b-9 (§4.3, llhttp y multipart-parser-c fuera); L0.5, la sincronía con las otras líneas, en la 3.0b-10 (§4.0.5); L4, el I/O sobre io_uring (§4.4), hecha en la 3.0b-11 (el anillo, el respaldo de epoll, los loops por núcleo, la conexión y los handlers en el loop); L5, la API de aplicación (§4.5), en dos betas: la primera parte en la 3.0b-12 (un contexto por petición, las vistas, el escritor de la respuesta, solo grupos y endpoints, un web cerver siempre sobre los event loops) y la segunda en la 3.0b-13 (las respuestas y la autenticación diferidas, el cliente HTTP propio sobre el loop, multipart en streaming y sus bodies fuera del loop); L5.1, lo que L5 dejó, en la 3.0b-14 (§4.5.4: los settings por grupo, las diferidas que nadie completa, el paro sin resets, los headers instalados y el core de la 1.9.1); L5.2, la sincronía con el core de la 1.9.2 a la 1.9.4, en la 3.0b-15 (§4.5.5); L5.3, los arreglos, en la 3.0b-16 (§4.5.6: el core de la 1.9.5, el multipart sin truncar, los dos headers instalados que eran internos); L6a, el SHA-1, el SHA-256 y el base64 propios, en la 3.0b-17 (§4.6: sha-2 y fastbase64 fuera, cerrada por corrección); lo que L4 dejó para medir pasa a la beta de optimización (§4.5.3), con su número por definir, y L6b … L9 son las betas que siguen a la 3.0b-17; el drenado con un solo deadline y el tope de conexiones del cliente HTTP, en la 3.0b-19 (§4.5.7); el resto del core de la 1.9.6, los listeners en los event loops y las rutas por puerto, en la 3.0b-20 (§4.5.8); L9, los WebSockets en los event loops, en la 3.0b-21 (§4.9); L7a, el servidor de HTTP/2 en los event loops, en la 3.0b-22 (§4.7) |

**Las citas `archivo:línea`:**

- son relativas a `src/cerver/` salvo que se indique otra cosa;
- corresponden a `nightly` en la 2.1b-13, con las rutas de antes de la 3.0b-2 (la tabla de §11 da las nuevas);
- cada fase mueve las líneas, así que se re-verifican antes de tocar cada zona.

---

## 1. Visión y principios

**Las líneas de cerver:**

| Línea | Ramas | Qué es |
|---|---|---|
| 1.x | `core` / `beta` | El core sin HTTP |
| 2.0.x | `http` / `http-beta` | La línea estable, la que corre en producción |
| 2.1.x | `nightly` / `nightly-beta` | El event loop, keep-alive, pools, WebSocket, TLS y HTTP/2. Sale cuando está completamente validada |
| **3.0** | **`labs` / `labs-beta`** | **Todo el código de nuestra autoría.** No sale hasta llegar a su meta final (§2) |

**`labs` es el laboratorio de cerver.** Puede romper la API, la ABI y la arquitectura cuando el cambio lleva a un
mejor diseño; cada ruptura va a `incompatibilities.md` con la beta que la trae.

**Los principios de cerver se conservan:** ligero, enfocado al rendimiento y personalizable. Se suman:

1. **El código es nuestro.** Los módulos que vinieron de otros proyectos se reemplazan por implementaciones propias:
   - el JSON de Jansson;
   - el JWT de libjwt;
   - el parser de llhttp;
   - el SHA-256 de sha-2 y el base64 de fastbase64 (`utils/`);
   - lo que hoy se toma de OpenSSL que no es criptografía (SHA-1, la limpieza de memoria) y de zlib (deflate).

   Tampoco se agregan dependencias nuevas: io_uring se usa con syscalls propias, sin liburing.
2. **La criptografía no se escribe.** RSA, ECDSA, EdDSA, HMAC y TLS van detrás de una interfaz propia
   (`cerver/crypto`), con OpenSSL como proveedor por default e intercambiable (BoringSSL, libsodium, PKCS#11). Los
   bytes aleatorios salen del CSPRNG del kernel (`getrandom ()`, como ya hace `sessions.c:46`), no de un generador
   propio. Escribir criptografía de clave pública o un TLS propio es la forma más rápida de perder el «más seguro».
   La excepción, desde la 3.0b-39: el HMAC con SHA-256 se calcula con el SHA-256 propio (el de `crypto/sha256.c`,
   que ya existía) a partir de los dos hashes que la llave guarda de su secreto; los de SHA-384 y SHA-512 siguen en
   el proveedor.
3. **Ganar se mide, no se promete.** Cada módulo se compara contra las mejores implementaciones de la industria (§5)
   en x86_64 y arm64, con un método reproducible. Un módulo propio entra cuando no pierde contra el que reemplaza, y
   la 3.0 sale cuando les gana a todos sus competidores.
4. **Seguro por construcción.** Cada parser es estricto por default, y lo lenient se pide de forma explícita y
   acotada. Cada módulo pasa:
   - las suites de conformidad públicas;
   - fuzz diferencial contra la implementación que reemplaza;
   - mutantes;
   - inyección de fallos.
5. **Personalizable sin costo.** Cada módulo recibe su allocator (una arena por petición o por documento) y nunca
   llama a `malloc ()` en el camino caliente; los límites son configurables con defaults seguros; SIMD siempre con una
   versión escalar equivalente.
6. **Igual desde C y desde Python.** La API se diseña para que pycerver la ligue sin copias ni callbacks por
   petición; pycerver 2.0 acompaña a la 3.0 (§8).

## 2. La meta final: cuándo sale la 3.0

La 3.0 sale de `labs` a `master` («Release 3.0») cuando se cumplen las cinco condiciones:

1. **`thirdparty.md` ya no existe.** `src/` e `include/` no tienen código ajeno. Las dependencias externas son solo:
   - libc y pthreads;
   - el proveedor de criptografía;
   - zlib, opcional con un flag de build, hasta que deflate sea propio (L6).
2. **Cada módulo le gana a sus competidores** (§5) en x86_64 y en arm64, en throughput, latencia (p99 y p99.9),
   memoria y asignaciones, medidos en la máquina oficial.
3. **La conformidad completa:**
   - JSON: RFC 8259 y JSONTestSuite.
   - JWT: RFC 7515, 7518, 7519, 7520 y 8037, y Wycheproof a través del proveedor.
   - HTTP/1.1: RFC 9110 y 9112, con las suites de request smuggling.
   - HTTP/2: RFC 9113 y 7541 (h2spec).
   - WebSocket: RFC 6455 y 7692, con autobahn 517 de 517.
4. **El gate de `labs`** (§6) en verde sobre el release.
5. **pycerver 2.0** con toda la API, y aplicaciones reales validadas con la 3.0 fuera de este repositorio (§6).

**El orden con las otras líneas:** la 3.0 llega a `master` después de la 2.1. Antes de su PR, `labs` registra la
historia de `master` con `git merge -s ours origin/master` (como la 2.0 con la 1.x). Después de la 3.0, la línea 2.x
sigue con arreglos (2.1.N) desde `http`.

---

## 3. Lo que hay hoy (la base, 2.1b-13)

**El código ajeno** (`thirdparty.md`):

| Módulo | Origen | Licencia | Líneas `.c` | Quién lo usa |
|---|---|---|---|---|
| `http/json/` | Jansson 2.13 | MIT | 5 809 | `http/auth.c`, `http/admin.c`, `http/http.c`, `http/response.c`, `http/tree.c`, `http/jwt/jwt.c` |
| `http/jwt/` (salvo `key.c`) | libjwt 1.12 | MPL 2.0 | 2 182 | `http/auth.c`, `http/http.c` |
| `http/parser/` | llhttp 9.4.3, generado por llparse | MIT | 11 266 | `http/http.c`, `http/stream.c`, `http/access.c`, `http/websockets/client.c` |
| `utils/sha256.c` | sha-2 (Alain Mosnier) | Unlicense o 0BSD | 268 | `sessions.c`, `game/lobby.c` |
| `utils/base64.c` | fastbase64 (modp_b64, base64simd y aklomp/base64) | BSD 2-Clause | 763 | `http/jwt/jwt.c`, `http/websockets/handshake.c`, `http/http.c` |

**sha-2 y fastbase64 no estaban en `thirdparty.md`** hasta la 3.0b-1: se encontraron al buscar atribuciones en
`src/` e `include/` (sus comentarios de origen y los nombres `chromium_base64_*` y `MODP_B64_ERROR`). Antes de dar por
cerrada L6, una revisión de origen de todo el árbol (los nombres heredados, como el `bsem` de los semáforos binarios,
y los archivos sin historia propia) confirma que no queda nada más.

**OpenSSL y zlib fuera de `jwt/`:**

| Uso | Dónde | Qué lo reemplaza |
|---|---|---|
| `RAND_bytes ()`, el id de una petición | `http/request.c:315` | `getrandom ()` detrás de `cerver/crypto` (L0) |
| `RAND_bytes ()`, la llave del handshake del cliente | `http/websockets/handshake.c:77` | Ídem |
| `RAND_bytes ()`, las máscaras de los frames | `http/websockets/websocket.c:422` | Ídem |
| `EVP_Digest (… EVP_sha1 ())`, el accept del handshake | `http/websockets/handshake.c:105` | `cerver/crypto` con el proveedor (L0), y un SHA-1 propio (L6) |
| `OPENSSL_cleanse ()`, el material de una llave | `http/http.c:690` | `cerver/crypto` (L0) |
| Las llaves y firmas del JWT | `http/jwt/key.c`, `http/jwt/jwt.c` | `cerver/crypto` con el proveedor (L2) |
| zlib, gzip de las respuestas | `http/compression.c` | Deflate propio (L6) |
| zlib, permessage-deflate | `http/websockets/deflate.c` | Ídem |

`http/http.c:20-21` incluye `openssl/sha.h` y `openssl/crypto.h`, pero de ellos solo usa `OPENSSL_cleanse ()`.

**Lo que ya es propio y se reusa:**

- el base64url canónico de `utils/base64.c` (2.0b-67, sobre el código de fastbase64);
- `jwt/key.c` (las llaves contra el algoritmo al arrancar, desde la 2.0b-67);
- `collections/arena.c`, `collections/freelist.c` y `collections/pool.c`;
- el `getrandom ()` de `sessions.c:46`;
- WebSocket completo (`http/websockets/`, F6a y la 2.1b-13);
- la lista de cabeceras y la respuesta estructurada de F1 (`HttpHeaders`, `HttpResponseMessage`).

**Lo que asigna una petición** (`test/performance.sh`, la 2.1b-13): GET 0; POST JSON 14, todas del `json_loads ()` del
handler; un GET con dos parámetros de query, 15; un multipart con un campo y un archivo, 45.

---

## 4. Fases

**Cada fase es al menos una beta 3.0b-N** de `labs` → `labs-beta`, y cierra con:

1. gcc con `TYPE=development|test|beta|production`, `CC=g++` y clang, sin warnings con `WERROR=1`, sobre `gcc:16.2`
   / `debian:trixie-slim`;
2. el gate de `labs` en verde (§6);
3. sus benchmarks contra los competidores (§5), con los resultados en `benchmarks/competitors/results/`;
4. los bindings de pycerver al día cuando la fase cambia la API (§8);
5. el commit dedicado «Updated version to Beta 3.0b-N» con su `CHANGELOG.md`;
6. el estado al día en este roadmap.

**Cada fase lleva su plan aprobado** antes de implementarse. Los números de las betas son tentativos: una fase grande
puede ocupar varias.

| Fase | Beta | Contenido | Prerrequisito |
|---|---|---|---|
| **L0** | 3.0b-1 | La línea, Apache-2.0, `cerver/crypto`, la inyección de fallos, el arnés de competidores | 2.1b-13 publicada |
| **L0.1** | 3.0b-2 | La estructura: subcarpetas, archivos partidos, headers internos en `src/`, paraguas | L0 |
| **L0.2** | 3.0b-3 | La documentación de los headers: Doxygen con sintaxis Javadoc y su gate | L0.1 |
| **L0.3** | 3.0b-4 | El backlog de la revisión: los fixes de la 1.9b-2 y de la 2.0b-75, lo sin uso quitado, el dueño del stream de WebSocket, los analizadores estáticos | L0.2 |
| **L0.4** | 3.0b-5 | El event loop, keep-alive y los pools de `nightly` (sus F3, F4 y F5) | L0.3 |
| **L1** | 3.0b-6 | El JSON propio: el módulo `cerver/json`, medido y con su suite, junto al de Jansson | L0.4 |
| **L1** | 3.0b-7 | El JSON propio: la migración de HTTP y Jansson fuera de la API pública | 3.0b-6 |
| **L2** | 3.0b-8 | El JWT propio | L1 |
| **L3** | 3.0b-9 | El parser HTTP/1.1 propio | L0.2 |
| **L0.5** | 3.0b-10 | La sincronía antes de L4: F4b y la 2.1b-20 de `nightly` (con el Release 1.9 y la 2.0b-77), la política de versiones y métodos de HTTP Garden | L3 |
| **L4** | 3.0b-11 | La arquitectura de I/O: io_uring con syscalls propias, epoll de respaldo, un loop por núcleo, la conexión sobre completions, los handlers en el loop | L0.5 |
| **L5** | 3.0b-12 | La API de aplicación, primera parte: un contexto por petición, las vistas, el escritor de la respuesta, solo grupos y endpoints, un web cerver siempre sobre los event loops | L4 |
| **L5** | 3.0b-13 | La API de aplicación, segunda parte: los handlers y la auth asíncronos, el cliente HTTP propio sobre el loop, multipart en streaming | 3.0b-12 |
| **L5.1** | 3.0b-14 | Lo que L5 dejó: los settings por grupo y por endpoint que faltaban, las diferidas que nadie completa, el paro sin resets, la segunda pasada de los headers instalados; y el core de la 1.9.1 (§4.5.4) | L5 |
| **L5.2** | 3.0b-15 | La sincronía con el core de la 1.9.2, la 1.9.3 y la 1.9.4 (el que la 2.0 lleva), los puertos de las suites de HTTP y la caché de DNS del cliente (§4.5.5) | L5.1 |
| **L5.3** | 3.0b-16 | Los arreglos: el core de la 1.9.5, el multipart sin truncar, los headers instalados que eran internos (§4.5.6) | L5.2 |
| **L5.4** | 3.0b-19 | El drenado con un solo deadline, la rueda de timers, el accept con io_uring, el loop que vuelve atrasado y el tope de conexiones del cliente HTTP (§4.5.7) | L5.3 |
| **L5.5** | 3.0b-20 | El resto del core de la 1.9.6, los listeners en los event loops, las rutas por puerto y el 308 con su `Location` (§4.5.8) | L5.4 |
| **LO** | por definir | La optimización: lo que L4 y L5 dejaron para medir, y la decisión de la implementación de máximo rendimiento | L5.3 |
| **L6a** | 3.0b-17 | SHA-1, SHA-256 y base64 propios, hecha (§4.6) | L0.2 |
| **L6b** | 3.0b-18 | Inflate, deflate y gzip propios, hecha (§4.6) | L0.2 |
| **L7** | L7a, 3.0b-22, hecha, con sus arreglos en la 3.0b-23; L7b, 3.0b-25, hecha (§4.7); L7c, 3.0b-26, hecha | HPACK y HTTP/2 | L4, L5 |
| **L8** | L8a, 3.0b-24, hecha (§4.8); L8b, 3.0b-28, hecha | TLS con el proveedor, sobre el ring | L4, LO |
| **L9** | 3.0b-21 | WebSocket sobre el I/O nuevo, hecha (§4.9) | L4, L5 |
| **Release** | → 3.0 | §2 | 2.1 en `master` |

**Fuera de la meta:** la implementación mayor de game (los `GameSettings` de la aplicación, un lobby sobre el loop)
pasa a una 3.x. La auth asíncrona de F7 llega por la API de L5 (un cliente HTTP propio sobre el ring en lugar de
`curl_multi`), en el plan de esa fase. **macOS está fuera del roadmap** (decisión del 2026-11-18): la 3.0 es específica
de Linux, sin kqueue ni `.dylib`.

### 4.0 L0 — La línea (3.0b-1)

1. **Las ramas:**
   - `labs` nace de la punta de `nightly` (la 2.1b-13, `b8217b7b`);
   - `labs-beta`, de la punta de `nightly-beta` (`a6f32f14`, tag `2.1b-13`);
   - así `labs-beta` tiene a `labs` como ancestro, y el PR de la 3.0b-1 solo trae lo suyo.
2. **Sin merges entre líneas:** el `.gitattributes` pierde las seis líneas `merge=ours` de `nightly` y conserva la de
   `test/fuzz/corpus/** -text`. La sincronía es por ports a mano (§8).
3. **Los workflows (§7):**
   - el nombre y la imagen de `labs-beta` en `pre-release.yml` y `beta.yml`;
   - la imagen `labs` en `build.yml`;
   - el gate de `labs` en `scheduled.yml`.
4. **La licencia:**
   - `LICENSE.md` con el texto de Apache-2.0;
   - un `NOTICE` con el copyright de cerver y la referencia a `thirdparty.md`;
   - `thirdparty.md` sigue mientras haya código ajeno: L1, L2 y L3 le quitan cada una su fila;
   - el MIT de Jansson y llhttp y el MPL 2.0 de libjwt (por archivo) son compatibles con Apache-2.0 mientras sus
     archivos estén en el árbol.
5. **`cerver/crypto`, la frontera con el proveedor:**
   - `include/cerver/crypto/random.h` y `src/cerver/crypto/random.c`: bytes aleatorios desde `getrandom ()`, con el
     ciclo de `sessions.c:46` movido aquí. `sessions.c`, `http/request.c:315`, `handshake.c:77` y
     `websocket.c:422` lo usan;
   - `include/cerver/crypto/hash.h` y `src/cerver/crypto/hash.c`: SHA-1 y la limpieza de memoria;
   - `src/cerver/crypto/openssl.c`: el proveedor, con `EVP_Digest ()`; la limpieza, `explicit_bzero ()`;
   - `handshake.c:105` y `http/http.c:690` lo usan, y `http/http.c` deja de incluir OpenSSL;
   - el proveedor se elige al compilar (`CRYPTO=openssl` en el `makefile`, el único por ahora);
   - **los nombres llevan el prefijo `cerver_crypto_`**, para no chocar con los `crypto_*` de libsodium si un día es
     el proveedor;
   - `http/jwt/` sigue con OpenSSL directo hasta L2.
6. **La inyección de fallos en los tests** (`test/faults/`, el binario `test/bin/faults`):
   - `test/faults/faults.c` define `malloc`, `calloc`, `realloc` (sobre los `__libc_*` de glibc) y `pthread_create`
     (sobre el siguiente, `dlsym (RTLD_NEXT)`) en el binario de la suite: las llamadas de `libcerver.so` se resuelven
     a ellos, sin `LD_PRELOAD`;
   - un test arma la siguiente llamada de una función para que falle (`faults_arm ()`), en cualquier hilo o solo en
     el suyo, y en una asignación, solo la de un tamaño;
   - no se compila con un `SANITIZER` (reemplazan el allocator) ni corre con el `RUNNER` de `test/run.sh` (valgrind
     también lo reemplaza);
   - **los primeros tests y sus mutantes:** C14 (los frames que llegaron con el 101, sin memoria) y C8 (el hilo de un
     cliente que no se crea) mueren con su test; S4 (el hilo de una conexión del servidor que no se crea) prueba que
     la conexión termina, devuelve su lugar y no deja fds, y su mutante «sin el `CLOSED`» queda vivo: solo se nota
     con un envío de otro hilo a la vez, una carrera.
7. **El arnés de competidores** (§5):
   - `Dockerfile.competitors` compila a cada competidor desde su fuente en una versión fija (sus `ENV`: yyjson
     0.13.0, simdjson 5.1.1, Jansson 2.15.1, RapidJSON `297637bc`, llhttp 9.4.4, picohttpparser `dd573d8f`);
   - `benchmarks/competitors/build.sh` arma un binario por implementación con el driver de su módulo y `measure.c`
     (la mediana de 5 corridas, las asignaciones con su propio `malloc ()`, el RSS);
   - `run.sh` escribe `results/<arquitectura>.txt`. **La primera corrida** (aarch64, la Mac con otra carga, no
     cuenta como oficial): el JSON de cerver lee a 79–139 MB/s, yyjson a 2.1–3.8 GB/s y simdjson a 1.7–2.7 GB/s, con
     0–2 asignaciones contra 54–65 553; el parser de cerver iguala a llhttp 9.4.4 y picohttpparser hace de 1.5 a 3
     veces más peticiones por segundo. Es la línea base de L1 y L3.
8. **Este roadmap** reemplaza al de `nightly` en `labs`; `CLAUDE.md` y el README describen la línea.
9. **«Updated version to Beta 3.0b-1»**, con `incompatibilities.md` «3.0b-1 (from 2.1b-13)»: la licencia, `cerver/crypto`
   y los símbolos que cambian de lugar.
10. **pycerver:**
    - la rama `labs` de py-cerver nace de su `nightly` cuando esa rama tenga commits, con la versión 2.0b1, solo
      como tag de GitHub;
    - si todavía no los tiene, espera a L1: la 3.0b-1 no cambia nada que pycerver use.

### 4.0.1 L0.1 — La estructura (3.0b-2)

Antes de que L1–L9 agreguen archivos, el árbol se ordena por dominio. **El único cambio de símbolos** es que las
funciones con `_by_` pasan a `_with_` (`client_get_with_sock_fd ()`, `http_headers_find_with_name ()`, …); fuera de
eso `nm -D` de `libcerver.so` es el de la 3.0b-1. La 1.9b-3 de `core` adopta después la parte del core tal cual,
para que los ports entre líneas sigan siendo directos.

1. **Las carpetas** (archivos de una palabra; la tabla completa en §11):
   - arriba, solo `config.h`, `version.h` y el paraguas `cerver.h`;
   - el core: `core/` (el `Cerver`), `admin/`, `auth/` (la autenticación, las conexiones *on hold* y las sesiones),
     `client/`, `connection/`, `files/`, `handler/`, `load/` (el balancer), `network/`, `packets/` y `system/`, más
     `collections/`, `crypto/`, `game/` (con `types` en lugar de `gametype`), `threads/`, `types/` y `utils/`;
   - HTTP: `http/core/` (el `HttpCerver` y lo transversal), `http/headers/`, `http/requests/`, `http/responses/`,
     `http/routes/` y `http/security/`, más `json/`, `jwt/`, `parser/` y `websockets/`, que no cambian.
2. **Los archivos grandes se parten por sus regiones,** el `.c` y el `.h`: `cerver` (en `core/`), `http` (en
   `http/core/`), `admin`, `auth`, `client`, `connection`, `files`, `balancer` (en `load/`), `packets` y `headers`
   (en `http/headers/`). El header principal de cada módulo tiene sus tipos y sus partes lo incluyen; los includes
   van siempre al inicio de cada archivo, así que el header principal no incluye a sus partes y cada archivo incluye
   las partes que usa. Una función `static` que pasa a usarse desde otra parte se declara `CERVER_HIDDEN` en el
   `internal.h` de su carpeta.
3. **Los paraguas:** `<cerver/cerver.h>` incluye todo el core y `<cerver/http/http.h>` todo HTTP, cada parte
   incluida; no declaran nada.
4. **Lo interno vive en `src/`, junto a su `.c`** (el modelo de curl y libuv); `include/` solo tiene lo que se instala:
   - los headers que solo declaran funciones `CERVER_PRIVATE` (`access`, `recycle`, `compatibility`) se mueven a
     `src/` con su nombre;
   - las declaraciones internas de un header público pasan al `internal.h` de su carpeta en `src/`;
   - un header interno nunca tiene la misma ruta relativa que uno público (`-I include -I src`);
   - `http/json/` y `http/parser/` se quedan como están: L1 y L3 los borran, y `HttpReceive` embebe el `llhttp_t`.
5. **Los includes:** dentro de la librería (`include/` y `src/`) con comillas, `"cerver/..."`, como antes; los
   tests, los examples y los benchmarks, que la usan como un programa, con `<cerver/...>` (y comillas para los
   internos que leen). Al inicio de cada archivo, en bloques separados por una línea en blanco y en orden alfabético
   por la ruta dentro de cada bloque: la biblioteca estándar de C; el sistema (`pthread.h`, `sys/*`, …); las
   bibliotecas especializadas (OpenSSL, zlib, curl); `cerver/types/`; `cerver/collections/`; los archivos de arriba
   (`config.h`, `version.h`); el core de cerver; un bloque por paquete (`crypto`, `game`, `http` con todas sus
   carpetas, `threads`); `cerver/utils/`; y al final lo local de los tests y los examples.
6. **Los tests en espejo de `src/`:** los unit tests sueltos pasan a la carpeta de su módulo, con un binario por carpeta
   (`test/bin/network` corre `network`, `socket` y `udp`); `test/http/` en subcarpetas con un solo `test/bin/http`;
   `test/version.c` sigue en la raíz, como `version.h`. Los pares de integración, la app, los fuzzers, los examples y
   los benchmarks solo cambian sus includes.
7. **Lo que no cambia:** los nombres de los símbolos salvo `_by_` → `_with_` (el prefijo es por módulo, §10) y los
   nombres de archivo con abreviaturas, que se renombran con su módulo.
8. **El gate:** el de `labs` completo (§6), más `nm -D` igual al de la 3.0b-1 salvo los renombres; `make install`
   en un contenedor limpio y un programa que solo incluye los paraguas, sin `-I src`; cada header instalado compila
   solo; ningún header interno instalado; guards únicos; pycerver `labs` con las rutas y los nombres nuevos.
9. **pycerver:** la rama `labs` de py-cerver nace de su `nightly` (1.2b-1) con la 2.0b1.

### 4.0.2 L0.2 — La documentación de los headers (3.0b-3)

- **Doxygen con sintaxis Javadoc** en los headers públicos: `/** */`, `@brief`, `@param[in|out]`, `@return`,
  `@retval`, `@note`, `@warning`, `@since`, `@deprecated`, y el alias `@threadsafety` para el contrato de hilos.
- **Qué se documenta:** la API estable completa (core, collections, threads, utils, crypto, websockets, game); lo que
  L1–L5 reemplazan nace documentado en su fase.
- Los `.c` siguen con `//` para el porqué; los headers internos con `@internal`; en los headers, `#pragma region`
  pasa a grupos de Doxygen (`@defgroup`, `@{ @}`). En inglés.
- Un `Doxyfile`, `make docs`, y la guía de comentarios en `CLAUDE.md`.
- **El gate:** Doxygen sin warnings (`WARN_AS_ERROR = FAIL_ON_WARNINGS`, `WARN_NO_PARAMDOC = YES`) y `clang
  -Wdocumentation -Wdocumentation-unknown-command` en el job de clang con `WERROR=1`. Desde esta beta, un símbolo
  público sin documentar no entra.
- **La referencia** se genera en el CI como artifact y se publica con el release 3.0. El wiki (`docs/`) no se toca
  hasta el release.
- **Hecha en la sesión 47 (2026-11-13), sin commit:** la referencia sale en `reference/` (no en `docs/reference/`:
  `docs/` es el submódulo del wiki); `Dockerfile.docs` con Doxygen 1.9.8 y el job `docs` de `build.yml`; el `INPUT`
  del `Doxyfile` lista las carpetas documentadas, y `http/json/`, `http/parser/` y `http/jwt/jwt.h` (de terceros)
  quedan fuera; `-Wdocumentation` va en todo build de clang, con `-Wno-documentation-deprecated-sync` (un
  `@deprecated` no agrega el atributo). La guía está en `CLAUDE.md` (Conventions).
- **La sincronía con `core`** (la 1.9b-1): `core` no tenía nada que `labs` no tuviera; `core` recibió el layout de la
  3.0b-2, `crypto/random`, `_by_` → `_with_`, la licencia y la misma documentación, y los archivos del core solo
  difieren en las partes web de `cerver` y `handler`, el paraguas y lo de OpenSSL de `crypto/`. Un arreglo del core
  se hace en las dos ramas.

### 4.0.3 L0.3 — El backlog de la revisión (3.0b-4)

- **El port de la 1.9b-2 de `core`:** el stop desde una señal con un pipe, los reemplazos que liberan, las variantes
  seguras de collections, jobs y lobby, las referencias de los argumentos de los eventos, los límites del admin,
  `config.h` sin `__USE_*`, `str_set ()` que crece, la copia acotada, `test/faults/core.c` y los analizadores
  estáticos (`test/analyze.sh`, `.clang-tidy`, `test/suppressions.txt`, `Dockerfile.analyze`, el job `analyzers`).
- **Lo de HTTP de la 2.0b-75:** el video con RFC 9110 (200, 206 inclusivo, 416), los custom data que liberan el
  anterior, el pool de las respuestas y de los JWT, `http_request_set_dirname ()` con su último carácter, los
  timeouts sin aviso, los pares sin memoria (`test/faults/http.c`) y el aviso MIT de multipart-parser-c (L3 lo
  reemplaza).
- **Lo sin uso se quita** (en `core` y `http` quedó deprecado): `cerver_set_sockets_pool_init ()` y
  `CERVER_DEFAULT_SOCKETS_INIT`, `lobby_stats_set_threshold_time ()`, `lobby_get ()` y `lobby_search_with_id ()` (sin
  referencia), `timer_get_gmt_time ()` y `timer_get_local_time ()`, `game_set_player_comparator ()` y su campo, los
  `threshold_time` de las conexiones, los clientes, el admin y los lobbies, `CONNECTION_DEFAULT_BAD_PACKETS`,
  `SERVICE_CONNECTION_NAME_SIZE`, `SERVICE_DEFAULT_MAX_SLEEP`, los `GAME_DEFAULT_*` y `ClientEvent::request_type`.
- **El dueño del stream de WebSocket:** las piezas y el fin de un hilo que no empezó el stream son un error y no
  sueltan el mutex del dueño (`test_server_foreign_stream`).
- L1 y las fases siguientes se recorren una beta.

### 4.0.4 L0.4 — El event loop, keep-alive y los pools de `nightly` (3.0b-5)

- **El port de F3, F4 y F5 de `nightly`** (la 2.1b-15, la 2.1b-16 y la 2.1b-17, con lo que la 2.1b-18 les cambió),
  a mano sobre la 3.0b-4: `CERVER_HANDLER_TYPE_EVENTS` con sus pollers, la rueda de timers, los loops y su grupo;
  keep-alive en los dos modelos; los pools con nombre, sus lanes y las rutas de health y de ready;
  `thpool_has_queued ()`. Lo que la 3.0b-4 quitó se queda fuera, y las marcas `@since` son de la 3.0b-5.
- **El stop:** el thread de `cerver_start ()` con event loops espera en el extremo de lectura del `stop_pipe` de la
  3.0b-4 (`event_loop_group_stop_pipe_check ()`), sin el eventfd `stop_fd` de `nightly`
  (`test_server_events_stop_from_signal`).
- **Con lo de `nightly`:** el drain de `test/http/disconnect.c` (`disconnect_cases_drain ()`) y el `override` del
  `DEFINES` del `makefile`.
- **El rendimiento:** `test/performance.sh` pide el 90 % de las req/s de THREADS con EVENTS y el 150 % con una conexión
  que se conserva; `nightly` todavía no llega al 150 % (su 2.1b-19), y L4 reemplaza este I/O.

### 4.0.5 L0.5 — La sincronía antes de L4 (3.0b-10)

La decisión del usuario (2026-11-16): antes del trabajo pesado (L4), `labs` se pone al día con lo que las otras líneas
publicaron en el código que comparte, en una beta propia porque el port es grande. La numeración de las fases que
siguen se corrió una beta.

- **El port de la 2.1b-19 de `nightly`** (F4b, la forma completa del keep-alive) **sobre el parser de la 3.0b-9:** los
  hilos de los pools leen la siguiente petición de una conexión ociosa (`events/idle.c`, el `ThpoolWaiter` del core),
  con `http_receive_execute ()` y su `HttpReceiveParse` en lugar del errno de llhttp, y con `http_connection_strip ()`
  / `_restore ()` sobre el `head_buffer`; los pares del query y del form en la arena de la petición, junto a las vistas
  de la 3.0b-9 (`strings_in_arena`).
- **El port de la 2.1b-20,** que trae el core del Release 1.9 de `core` y lo de HTTP de la 2.0b-77 de `http`: un envío
  que agota su timeout termina su conexión, los argumentos compartidos de los eventos del cliente, los arreglos de
  `files/` y de `auth/hold.c`, el static path sin memoria, `Connection: close` en una respuesta sin largo y la
  documentación corregida del core. El NUL después de un valor de la copia de Jansson no aplica: el JSON propio ya lo
  rechazaba, y sus casos entraron como regresión.
- **La política de HTTP Garden** (la decisión del usuario): todo HTTP/1.x se sirve, con un menor arriba de 1 leído como
  1 (RFC 9112 §2.3), y un token que no es un método de la tabla es 501 (RFC 9110 §9.1,
  `CERVER_HTTP_PARSER_ERROR_METHOD_UNKNOWN`).
- **El test de un hilo que devuelve una conexión reportada** a su loop que rechaza (`test_keepalive_events_reported_rejecting ()`),
  que mata el mutante que la 2.1b-20 dejó vivo.
- Las decisiones que esperaban (el backlog del contexto): la verificación de cada firma de RSA se queda (§4.2), la
  tolerancia de `iat` sigue en 0, las llaves de Ed25519 de orden chico se aceptan, y el parser de multipart no lleva
  atribución.

### 4.1 L1 — El JSON propio

L1 son dos betas (decisión del 2026-11-15): la 3.0b-6 entrega el módulo completo junto al de Jansson, sin romper
nada, y la 3.0b-7 migra HTTP y saca a Jansson de la API pública.

**Las decisiones** (2026-11-15):

- **Dónde vive:** `cerver/json/`, un paquete fuera de `http/` (el JSON no es solo de HTTP): `include/cerver/json/`,
  `src/cerver/json/`, `test/json/`. Tipos `CerverJson*` y funciones `cerver_json_*`.
- **El modelo:**
  - un DOM inmutable, con valores de 16 bytes contiguos en la arena del caller (o en una propia del documento): un
    texto que cabe en un chunk se lee sin un `malloc ()`, y la memoria es lineal y acotada por el texto;
  - un lector por eventos sobre un texto completo, que da los mismos errores en las mismas posiciones; el modo
    incremental se diseña con L4;
  - un escritor que serializa a un búfer del caller o a una arena, sin un `malloc ()` por valor;
  - los límites (profundidad, tamaño, valores) y los flags van por llamada: nada global ni por hilo.
- **RFC 8259 por default:** cualquier valor en el tope; las claves repetidas se aceptan y en la búsqueda gana la
  última (como Jansson, Python y JavaScript); un NUL escapado se acepta con su largo. Un flag rechaza las repetidas
  y otro el NUL. Sin modos lenient.
- **Los números:** `int64` y `uint64` exactos y real; un entero que no cabe es un error (un flag lo lee como doble) y
  un real que desborda siempre lo es. Los algoritmos, escritos de cero: Clinger, Eisel-Lemire y un respaldo exacto
  por dígitos para leer; el doble más corto que regresa igual (Schubfach) para escribir. La tabla de potencias de
  cinco la genera `benchmarks/tables.py`.
- **La salida:** el escritor escribe por default como Jansson (`", "` y `": "`), para que los cuerpos de hoy no
  cambien; compacto e indentado son flags.
- **El SIMD:** primero la versión escalar con SWAR; un kernel SIMD se queda solo si le gana en el arnés.
- **El JWT** sigue con la copia de Jansson, interna, hasta L2, que borra a los dos: la fila del JSON de
  `thirdparty.md` muere en L2.
- **La API vieja:** ruptura limpia en la 3.0b-7, sin capa de compatibilidad.
- **El JSON en el core (#207):** el módulo ya vive fuera de `http/`; a `core` llega por port si la 1.x lo pide.

**La 3.0b-6:**

- el módulo: `json`, `document`, `value`, `pointer` (RFC 6901), `events` y `writer`, con sus internos (`scan`,
  `text`, `number`, `tables`);
- `http_request_json ()`: el body de una petición como un valor, leído una vez en la arena de la petición;
- las pruebas:
  - las unidades de `test/json/`, con libc de oráculo para los números y la salida comparada byte a byte con la de
    Jansson;
  - JSONTestSuite a commit fijo (`test/conformance/`, `Dockerfile.conformance`): los `y_`, los `n_` y cada `i_` con
    su veredicto en `test/conformance/json.txt`;
  - los fuzzers `json` (los lectores entre sí y la ida y vuelta), `compare` (contra la copia de Jansson, con las
    diferencias decididas), `number` (contra libc), `writer` y `scan`;
  - los fallos de memoria en `test/faults/json.c`;
- los tests y el fuzzer de Jansson pasan a `test/jansson/` y al target `jansson`;
- **la barra:** no pierde en ninguna métrica contra Jansson, y el POST JSON cuesta 0 asignaciones; la brecha contra
  yyjson, simdjson y RapidJSON queda medida en `benchmarks/competitors/results/`.

**Lo que la 3.0b-6 decidió al medir** (2026-11-15, en la Mac: las cifras de la máquina oficial siguen pendientes):

- **La búsqueda por clave:** recorrer los miembros de un objeto perdía contra la tabla hash de Jansson (gana la
  última clave, así que se comparaban todos). Cada objeto lleva ahora, después de su último miembro, un
  **directorio** (la firma de cada clave, sus primeros 4 bytes, y dónde está) que se compara de 4 en 4 desde el
  último miembro, y con más de 32 miembros una **tabla** por el hash de sus claves, con una semilla del proceso; una
  tabla que claves elegidas llenan no se usa, y su objeto se busca en el directorio. Las distancias entre los
  valores son de 32 bits: ningún límite toma un texto de más de `CERVER_JSON_SIZE_MAX` (2^30 bytes).
- **El SIMD:** un kernel NEON para el scan de los strings se escribió y se midió contra el de 8 bytes por palabra
  (SWAR), y no leyó más rápido ningún caso, tampoco los strings largos (el caso `texts` del arnés): no se quedó.
  Los de x86_64 (SSE2, AVX2 con despacho) esperan a la máquina oficial, donde se pueden medir.
- **El escritor** escribe sin una llamada los bytes que caben y busca de 8 en 8 la parte de un string que sale
  como está.

**Lo que midió** (`benchmarks/competitors/results/aarch64.txt`, la mediana de 5 corridas; MB/s, y millones por
segundo en la búsqueda de 4 claves del documento chico). `legacy` es la copia de Jansson que el módulo reemplaza:

| Caso | Operación | cerver | legacy | Jansson 2.15.1 | yyjson | simdjson | RapidJSON |
|---|---|---|---|---|---|---|---|
| `small` | leer | 1 063.7 | 96.2 | 108.4 | 2 974.5 | 2 498.6 | 478.0 |
| `small` | escribir | 827.0 | 186.9 | 201.0 | 2 992.1 | 947.3 | 691.2 |
| `small` | buscar | 58.0 | 45.4 | 40.6 | 40.1 | 41.6 | 43.4 |
| `records` | leer | 1 061.1 | 83.9 | 105.3 | 2 671.2 | 2 673.5 | 549.7 |
| `records` | escribir | 860.2 | 203.7 | 240.8 | 3 053.6 | 972.3 | 770.0 |
| `numbers` | leer | 1 287.4 | 125.1 | 126.1 | 2 134.1 | 1 681.9 | 1 239.6 |
| `numbers` | escribir | 1 279.6 | 132.1 | 371.6 | 2 673.6 | 1 297.8 | 876.3 |
| `strings` | leer | 1 706.7 | 139.1 | 157.2 | 3 813.2 | 2 284.7 | 336.3 |
| `strings` | escribir | 1 595.2 | 545.2 | 394.1 | 3 967.0 | 3 651.6 | 1 283.8 |
| `texts` | leer | 9 737.0 | 182.9 | 207.7 | 4 988.9 | 8 606.4 | 366.2 |
| `texts` | escribir | 8 704.7 | 727.0 | 479.8 | 38 395.6 | 13 538.6 | 1 524.1 |

- **La barra se cumple:** ninguna métrica pierde contra Jansson (la copia y la 2.15.1), y la corrida más lenta de
  cerver queda sobre la más rápida de las dos en cada fila. Un documento chico se lee con 0 asignaciones (54 con
  Jansson) y uno grande con 2 (13 321). El POST JSON de `test/performance.sh` cuesta 0 asignaciones por petición
  con hilos, con eventos y con conexiones que se conservan (eran 14).
- **La brecha contra yyjson:** de 1.7 a 2.8 veces en la lectura (salvo los strings largos, que cerver lee al doble)
  y de 2.1 a 4.4 en la escritura; contra simdjson, de 1.3 a 2.5 en la lectura. cerver le gana a todos en la
  búsqueda por clave. La meta de L1 sigue después de la 3.0b-7.

**La 3.0b-7:**

- `http/core/admin.c`, `http/routes/tree.c`, `http/security/auth.c` y `http/responses/response.c` sobre el escritor
  nuevo, con los mismos bytes:
  - los tests de cadena exacta de cada documento (la info, las stats, los file systems y los workers de admin, el
    JSON de las rutas, los cuerpos de `http_response_json_*`, el JSON de un token) se escribieron primero y pasaron
    contra Jansson antes de migrar;
  - la única diferencia es la decidida en la 3.0b-6: un real sale con los menos dígitos que lo leen igual;
  - un miembro cuya cadena no es UTF-8 o cuyo real no es un número se sigue omitiendo de las stats, como hacía
    Jansson (`http_json_member_string ()` y `http_json_member_real ()`): el escritor fallaría el texto entero;
  - un GET de admin escribe su JSON en la arena de la petición, sin el árbol intermedio ni un `malloc ()` por
    valor, y un HEAD solo cuenta los bytes;
- los `decode_data` reciben los claims como un valor del JSON nuevo: el tipo `HttpDecodeData`
  (`void *(*) (const CerverJsonValue *claims)`), válido durante la llamada; los claims de un bearer se leen en la
  arena de la petición, sin claves repetidas ni NUL y con a lo más `HTTP_JWT_CLAIMS_DEPTH` (2^5) niveles;
- Jansson interno: sus headers en `src/cerver/http/json/`, sus objetos con `-fvisibility=hidden` (como el parser),
  fuera de `include/` y del paraguas `http/http.h`: `libcerver.so` exporta 87 símbolos menos, los `json_*`. Solo lo
  usa `http/jwt/jwt.c`, hasta L2;
- los tests, los examples y los benchmarks sin `json_*`; `incompatibilities.md` con la tabla de equivalencias;
- **la línea base de L2:** `GET /bench/auth` de `benchmarks/server` (un bearer HS256) cuesta 39 asignaciones por
  petición con el JWT derivado de libjwt, en los tres modos (`AUTH_MAX_ALLOCATIONS` de `test/performance.sh`);
- la rama `labs` de pycerver pasa a después de L2 (decisión del 2026-11-15): la 3.0b-7 y la 3.0b-8 cambian lo
  que liga (los `decode_data`, los nombres de los algoritmos del JWT).

**La meta de L1,** que sigue después de las dos betas: le gana a yyjson y a simdjson en lectura y escritura, con las
cifras de la máquina oficial.

### 4.2 L2 — El JWT propio

- JWS compacto (RFC 7515):
  - el header y los claims con el JSON de L1;
  - base64url de `utils/base64.c`;
  - las firmas a través de `cerver/crypto`, con `jwt/key.c` llevado a esa interfaz.
- **Los algoritmos:**
  - HS256/384/512, RS256/384/512, PS256/384/512, ES256/384/512 y EdDSA (RFC 8037);
  - la lista permitida es por cerver;
  - `none` nunca se acepta;
  - la llave decide el algoritmo, no el header.
- **Los claims** (RFC 7519): `exp`, `nbf` e `iat` con su tolerancia, `aud`, `iss` y `sub`, más los claims de la
  aplicación sin copias.
- **Las pruebas:**
  - los ejemplos de RFC 7520;
  - Wycheproof a través del proveedor;
  - fuzz del parser del token;
  - fuzz diferencial contra la libjwt del sistema.
- **Contra quién:** l8w8jwt, libjwt y jwt-cpp, en firmar y en verificar.
- **Al cerrar:** se quita libjwt (`jwt.c`, `jwt.h`, la tabla de algoritmos) y su fila de `thirdparty.md`.

**La 3.0b-8:**

- `cerver/crypto` con llaves y firmas (`key`, `signature`, y `jwk` y `openssl` adentro):
  - una `CerverCryptoKey` sale de un secreto, de un PEM sin passphrase o de un JWK (RFC 7517: `oct`, `RSA`, `EC`,
    `OKP`; uno con `use` o `key_ops` que no son de firmas se rechaza);
  - `cerver_crypto_sign ()` y `cerver_crypto_verify ()` sobre búferes del caller: HMAC, RSA PKCS #1 y PSS, ECDSA
    en R ‖ S con S baja, Ed25519 y Ed448;
  - `openssl.c` es el único archivo que incluye OpenSSL;
  - el proveedor revisa una llave hecha de sus números, limpia lo que un fallo deja en la cola de errores del hilo
    y **verifica cada firma de RSA antes de darla**: con OpenSSL 3.5 una asignación que fallaba dentro de una firma
    devolvía, como éxito, una firma que no verificaba (lo encontraron los fallos de memoria);
- `cerver/jwt` (`jwt`, `key`, `sign`, `verify`, `claims`), fuera de `http/`:
  - los 13 algoritmos; la llave lleva el suyo y un token nunca lo elige; `none` es el de ninguna llave;
  - `cerver_jwt_sign ()` escribe el token en un búfer del caller, sin memoria propia;
  - `cerver_jwt_verify ()`: el tamaño, las tres partes en base64url canónico, el header, la firma y solo después
    los claims, leídos en la arena del caller; el header que cerver escribe se compara como bytes;
  - la validación es un struct por llamada (`now`, la tolerancia, `exp` obligatorio, `iss`, `sub`, `aud`, el
    tamaño): nada es estado del proceso;
- HTTP sobre él: los tokens son los mismos bytes que los de la 2.x; `iat` y `sub` se revisan;
  `http_request_claims ()`; el archivo de una llave puede ser un JWK;
- libjwt y la copia de Jansson borrados, con sus dos filas de `thirdparty.md`: `libcerver.so` deja de exportar los
  56 `jwt_*`;
- las pruebas:
  - los ejemplos de RFC 4231, 7515, 7517, 7520, 8032 y 8037 en `test/crypto/` y `test/jwt/`;
  - Wycheproof a commit fijo por el proveedor y por el JWT (`test/conformance/jwt.c`): 25 archivos, 5 037 pruebas,
    con cada decisión y su razón en `test/conformance/jwt.txt`;
  - los fuzzers `jwt`, `jwk` y `differential` (contra la libjwt 1.17.2 del sistema); mientras las dos
    implementaciones convivieron, 30 minutos y 24.7 millones de tokens contra el JWT que se borra, sin diferencias
    (salvo un entero entre 2^63 y 2^64 en los claims, que el JSON nuevo lee y Jansson rechazaba);
  - los fallos de memoria de cada llamada, uno por uno (`test/faults/{crypto,jwt}.c`);
  - 133 mutantes de las reglas de seguridad: 128 muertos y 5 equivalentes;
- **la barra:** un bearer HS256 costaba 10 asignaciones por petición en los tres modos (eran 39), todas dentro del
  `HMAC ()` de OpenSSL. Desde la 3.0b-39 no cuesta ninguna: el HMAC con SHA-256 sale de los dos hashes que la llave
  guarda de su secreto, con el SHA-256 propio. El tope de la prueba es 0 desde que su servidor
  arranca un solo event loop (`EVENT_LOOPS` en `test/performance.sh`): cada loop guarda para la siguiente las
  conexiones que terminan (hasta las que tuvo a la vez), y con un loop por procesador una máquina más grande creaba
  más conexiones que las que cuenta la holgura de la prueba, en todas las rutas.

**Lo que midió** (2026-11-16, en la Mac con la máquina sola: las cifras de la máquina oficial siguen pendientes;
`benchmarks/competitors/results/aarch64.txt`, la mediana de 5 corridas, tokens por segundo y, entre paréntesis, las
asignaciones de uno). `legacy` es el JWT de libjwt sobre la copia de Jansson que el módulo reemplaza, medido desde
el árbol anterior al borrado:

| Algoritmo | Operación | cerver | legacy | libjwt 1.17.2 | l8w8jwt 2.5.0 | jwt-cpp 0.7.2 |
|---|---|---|---|---|---|---|
| HS256 | firmar | 1 389 563 (10) | 421 486 (66) | 395 529 (70) | 296 913 (12) | 569 364 (59) |
| HS256 | verificar | 1 083 364 (10) | 488 681 (53) | 433 513 (62) | 606 358 (20) | 553 022 (58) |
| HS512 | firmar | 1 159 333 (10) | 397 681 (66) | 363 462 (70) | 281 894 (12) | 502 360 (60) |
| HS512 | verificar | 890 798 (10) | 452 439 (53) | 403 972 (62) | 529 566 (20) | 495 291 (59) |
| RS256 | firmar | 3 072 (51) | 3 131 (85) | 2 025 (337) | 711 (146) | 3 137 (78) |
| RS256 | verificar | 101 554 (22) | 92 846 (65) | 40 532 (239) | 23 409 (36) | 93 867 (66) |
| PS256 | firmar | 3 012 (68) | — | — | 725 (144) | 3 113 (90) |
| PS256 | verificar | 95 949 (30) | — | — | 22 732 (36) | 88 557 (78) |
| ES256 | firmar | 86 038 (58) | 74 916 (119) | 34 931 (458) | 7 213 (559) | 76 389 (113) |
| ES256 | verificar | 31 000 (64) | 30 207 (105) | 21 596 (418) | 2 181 (1 577) | 30 078 (115) |
| ES384 | firmar | 10 788 (73) | 10 541 (134) | 8 594 (516) | 4 622 (655) | 10 609 (129) |
| ES384 | verificar | 4 995 (76) | 5 006 (117) | 4 571 (473) | 1 265 (2 032) | 5 029 (124) |
| EdDSA | firmar | 64 342 (7) | — | — | — | 59 501 (57) |
| EdDSA | verificar | 26 914 (7) | — | — | — | 26 304 (55) |

- **Contra el que reemplaza:** el HMAC firma 3.3 veces más rápido y verifica 2.2 (2.9 y 2.0 con SHA-512); RS256
  verifica 9 % más rápido, ES256 firma 15 % más rápido, y cada operación pide menos memoria (10 asignaciones
  contra 66 y 53 en el HMAC; de un tercio a dos tercios en las demás).
- **Una métrica pierde, por decisión: firmar con RSA es ~2 % más lento** (3 072 contra 3 131 con RS256; contra
  jwt-cpp, 2 % en RS256 y 3 % en PS256). Es lo que cuesta verificar cada firma de RSA antes de darla (una operación
  pública, ~3 % de la privada), la protección contra la firma inválida que OpenSSL 3.5 devolvió como éxito. Quitarla
  recupera la cifra y deja pasar esa firma. **Decidido por el usuario (2026-11-16, la 3.0b-10): la verificación se
  queda y el ~2 % es una pérdida aceptada de la meta.**
- **ES384 al verificar empata** (4 995 y 5 012 en dos corridas, contra 5 006 del que reemplaza): la curva es de
  OpenSSL en los dos y la diferencia está dentro del ruido.
- **Contra los competidores:** cerver le gana a libjwt y a l8w8jwt en todas las filas, y a jwt-cpp en todas menos
  en firmar con RSA (lo de arriba) y en el empate de ES384 al verificar.
- `test/performance.sh` con la máquina sola: el bearer en 10 asignaciones en los tres modos; **un check al margen
  falla desde la 3.0b-6** (POST JSON con 64 conexiones, conservadas contra una conexión por petición, mínimo
  150 %: 141 % en la 3.0b-6, 146 % y 152 % en la 3.0b-7, de 147 % a 149.7 % en la 3.0b-8); no lo tocan estas betas.

### 4.3 L3 — El parser HTTP/1.1 propio

- **Push-based e incremental,** como llhttp: acepta la petición partida en cualquier byte (lo exige
  `test/http/receive.c`).
- **Estricto por default (RFC 9112):**
  - solo `HTTP/1.0` y `1.1`;
  - `Transfer-Encoding` con `chunked` al final;
  - sin `Content-Length` y `Transfer-Encoding` a la vez;
  - sin espacios antes de `:`;
  - sin NUL ni CR sueltos;
  - límites de línea, de cabeceras, de chunks y de trailers.

  Lo lenient es un flag por caso, nunca uno global.
- **Sin copias:** el parser entrega vistas (`const char *` + largo) sobre el búfer de recepción; la lista de cabeceras
  de F1 guarda esas vistas.
- **SIMD** para buscar los delimitadores (como picohttpparser con SSE4.2 y AVX2, más NEON), con una versión escalar.
- **Las pruebas:**
  - el corpus de los fuzzers `request`, `lenient` y `pipeline`;
  - fuzz diferencial contra llhttp y picohttpparser;
  - las suites de request smuggling (CL.TE, TE.CL, TE.TE, las obs-fold, los espacios);
  - la matriz de `test/http/disconnect.c`.
- **El bug de llhttp 9.4.3** (el bucle infinito con un NUL bajo `LENIENT_HEADER_VALUE_RELAXED`) es un caso de la suite
  desde el día uno.
- **Al cerrar:** se borran `include/cerver/http/parser/` y `src/cerver/http/parser/` y su fila de `thirdparty.md`.

**Lo hecho en la 3.0b-9** (una sola beta: el módulo, la migración y el borrado de llhttp y de multipart-parser-c):

- **El módulo** `cerver/http/parser/{parser,head,body,multipart}.h` (API pública, `@since 3.0b-9`) y
  `src/cerver/http/parser/{internal.h,parser,head,body,fields,scan,tables,multipart}.c`. El modelo: **la cabeza entera
  y el cuerpo en stream.** La cabeza se lee del inicio de su búfer cada vez que llega más (el parser sigue desde la
  última línea que leyó, así que es O(n) en total), y sus campos son spans (offset + largo) sobre ese búfer: moverla
  es solo cambiar su base. El cuerpo (Content-Length, chunked con sus extensiones y trailers, hasta el cierre en una
  respuesta) se lee en cualquier byte y entrega vistas del búfer del caller. Multipart es la misma máquina de estados
  de multipart-parser-c, byte por byte, embebida en `HttpReceive` (sin un `malloc ()` por petición) y con los datos de
  cada parte buscados con `memchr ()`.
- **La conducta:** las mismas respuestas que con llhttp (`test/http/receive.c` y `disconnect.c` sin cambiar sus
  expectativas), con cada rareza de llhttp que el corpus y el diferencial encontraron replicada; solo dos diferencias,
  donde llhttp aceptaba lo que no debía (`incompatibilities.md`, 3.0b-9). Los 10 flags lenient con sus nombres y sus
  valores, en `HTTP_PARSER_LENIENT_MAP`.
- **La vía rápida del modo estricto:** la línea de la petición en una pasada (GET y POST comparados enteros, el target
  con el kernel de lo visible, la versión con su CRLF comparada entera) y cada campo en una pasada (el nombre con el
  kernel de los tokens hasta sus dos puntos, el valor con el de los valores hasta su CRLF, el nombre conocido por una
  tabla de su largo y su primer y último byte); lo que no es común va a la vía línea por línea, que da los mismos
  errores. Los campos especiales solo se leen otra vez cuando un campo puede serlo; el CRLF tras los datos de un chunk
  y la línea del siguiente tamaño sin extensiones se leen enteros.
- **El SIMD:** kernels de 16 bytes en NEON (arm64) y SSE2 (x86_64), la base de cada arquitectura, sin despacho; el de
  los tokens busca los dos nibbles de cada byte en dos tablas de 16 (`vqtbl1q_u8`, y `pshufb` con SSSE3);
  `CERVER_HTTP_PARSER_SCALAR` deja solo las palabras de 8 bytes (SWAR). AVX2 no se escribió: los valores son de 10 a
  120 bytes y 32 a la vez ahorra poco frente al despacho que pediría; queda para cuando haya cifras de x86 nativo.
- **Las pruebas:** el corpus de llhttp 9.4.3 (`test/conformance/http.{c,txt,sh}`: 246 iguales, 3 decididas, 4 con el
  flag relajado que cerver no tiene, 0 fallas), la región `smuggling` de `test/http/receive.c` (50 casos en cada corte,
  vista pasar contra llhttp antes), las unidades de `test/http/parser/parser.c` (cada byte en cada posición de un
  nombre, cada error, cada flag, los límites justo y un byte arriba), los diferenciales `llhttp` (contra llhttp)
  y `parts` (contra multipart-parser-c) con el código de arriba (`REFERENCES`), y las seis variantes de los kernels
  (NEON, SSE2, SSSE3 y las escalares) con las unidades y el corpus en x86_64 emulado y en arm64.
- **Lo medido** (`benchmarks/competitors/results/aarch64.txt`, la corrida sola del 2026-11-16 en arm64): le gana a
  llhttp 9.4.4 en los seis casos (`small` 2.23×, `browser` 1.42×, `post` 1.46×, `cookies` 1.54×, `chunked` 1.43×,
  `pipeline` 2.53×) y a http_parser 2.9.4 en todos (de 2.5 a 12 veces); contra picohttpparser gana `post` (1.06×) y
  `cookies` (2.57×: una cabecera de 1.8 KB), queda en 97 % en `browser`, 92 % en `chunked`, 85 % en `pipeline` y 80 %
  en `small`, donde pesa el costo fijo de su API (el estado, la segunda llamada para el cuerpo, el keep-alive) que
  picohttpparser no tiene. Multipart: 1.06× (`form`) y 20× (`upload`, 64 KiB) multipart-parser-c, sin asignaciones
  (una por cuerpo). `test/performance.sh`: las peticiones siguen en 0 asignaciones.

### 4.4 L4 — La arquitectura de I/O

- **Thread-per-core:**
  - un loop por núcleo, sin estado compartido entre loops;
  - cada uno con su listen fd (`SO_REUSEPORT`) o con el accept repartido;
  - una conexión vive y muere en su loop.
- **io_uring con syscalls propias:**
  - `io_uring_setup`, `io_uring_enter` e `io_uring_register`, más las barreras de memoria de los anillos, sin
    liburing;
  - accept y recv multishot, buffer rings provistos, archivos registrados;
  - `send` zero-copy para respuestas grandes;
  - timeouts del ring;
  - el kernel mínimo (propuesta: 6.1 LTS) se fija en el plan de la fase.
- **epoll de respaldo** detrás de la misma abstracción, para kernels sin io_uring o con io_uring bloqueado por
  seccomp.
- **Una rueda de timers** por loop y **una máquina de estados** por conexión: el header, el body, el handler, el
  envío, idle con keep-alive y pipelining en orden.
- **El trabajo bloqueante** (los handlers que hacen I/O, la auth custom) corre en pools nombrados, fuera del loop. Las
  respuestas vuelven al loop por una cola sin locks.
- **Las pruebas:**
  - la suite de aceptación de `test/http/server.c` (408, slowloris, idle, slow body, overload, drain, EINTR, sin fds);
  - los pares web en io_uring y en epoll;
  - nginx con keep-alive y reinicios bajo carga;
  - la inyección de fallos de las syscalls (una CQE con error, un ring lleno, `ENOBUFS`).
- **Lo de `nightly`:** F3–F5 (en `labs` desde la 3.0b-5) dejan lecciones y tests que se reusan, pero el diseño de L4
  es propio. **Riesgo:** el
  perfil seccomp por default de Docker bloquea io_uring; el plan de la fase define el perfil de las imágenes de test y
  el aviso al arrancar.

#### 4.4.1 La 3.0b-11

Las decisiones del usuario (2026-11-16): solo el loop escribe en el socket desde esta beta; el default sigue siendo el
pool y lo rápido se declara «loop» (el default cambia en L5); el kernel mínimo de io_uring es 6.1 LTS.

- **El anillo** (`events/ring.{h,c}`): `io_uring_setup`, `io_uring_enter` e `io_uring_register` con `syscall ()`,
  `SINGLE_ISSUER | DEFER_TASKRUN | SUBMIT_ALL | CQSIZE | CLAMP | R_DISABLED` (el anillo se crea en el hilo de
  `cerver_start ()`, que así reporta su error, y lo habilita el hilo de su loop), el fd del anillo registrado, el probe
  de las operaciones, un buffer ring por loop y la espera con `IORING_ENTER_EXT_ARG`.
- **La abstracción** (`events/backend.{h,c}`) es de completions: accept, lectura, envío, socket escribible y stop de un
  `EventHandle`. `uring.c` (accept multishot, lecturas a búferes provistos, cancelación por fd) y `epoll.c` (las mismas
  completions sobre epoll). `CERVER_EVENTS_BACKEND_MAP`: AUTO toma io_uring donde se puede y epoll con un aviso donde
  no; pedir io_uring donde no hay detiene el arranque.
- **El loop:** una cola MPSC sin locks y un despertar agrupado por eventfd; ningún mutex en el camino de una petición.
  `CERVER_IO_THREADS_PER_CORE` y la afinidad opt-in. Las conexiones de un loop tienen `TCP_NODELAY`.
- **La conexión:** solo el loop lee, envía y cierra. La respuesta de un handler de un pool llega al loop por la cola,
  los archivos salen con `sendfile ()` sin bloquear, y una petición termina cuando su respuesta salió. F4b (la lectura
  de las ociosas por los pools) y el follow se quitaron.
- **Los handlers en el loop:** el pool reservado `HTTP_POOL_LOOP_NAME` y `http_cerver_set_handlers_pool ()`. Las
  peticiones de un pipeline que el loop atiende salen en un solo envío (hasta 2^5 seguidas).
- **Las pruebas:** las unidades del anillo y de los dos backends, el eje del backend en las suites, la inyección de
  fallos de `syscall ()`, y `benchmarks/flood` (un cliente de carga por eventos con pipelining).

#### 4.4.2 Lo que pasa a la beta de optimización

L4 se cerró con la 3.0b-11 (decisión del 2026-11-18): lo que era su segunda parte se mide y se decide en la beta de
optimización (§4.5.3), después de L5.

- Lo que la 3.0b-11 dejó para medir contra lo simple: el recv multishot, los descriptores directos, los bundles y las
  arenas prestadas por loop (la memoria de una conexión ociosa).
- **El costo por petición que el perfil de la 3.0b-11 dejó a la vista** (`perf`, 4 loops, el handler en el
  loop):
  - el log de acceso: una línea por petición con su fecha (`strftime`), un `printf ()` con decimales y un `write ()`
    detrás del candado del log. Es lo primero del perfil y lo que impide escalar con varios loops; el arnés y la
    carga de `flood` lo apagan (`BENCH_QUIET`). Un log de acceso por loop, con búfer y sin candado;
  - el reloj: dos `gettimeofday ()` por petición (7 % de las muestras con el log apagado): la hora del paso del loop
    para el inicio de sus peticiones;
  - la dirección del cliente, que se interpretaba con `inet_pton ()` en cada petición (1.2 %): desde la 3.0b-12 solo
    la lee un cerver que confía en algún proxy;
  - los contadores por loop: las stats del cerver y de HTTP por petición son atómicos compartidos entre los loops
    (1.8 % hoy, con 4 loops).
- Las peticiones de un pool de hilos en un pipeline: hoy van una a la vez, cada una empieza cuando la respuesta de
  la anterior se envió.
- El reparto de las conexiones por CPU (`SO_ATTACH_REUSEPORT_CBPF`).
- El `send` zero-copy para las respuestas grandes, y los archivos sin bloquear al loop.
- Drogon, actix-web y fasthttp en el caso `server` del arnés de competidores.

### 4.5 L5 — La API de aplicación

- El handler, `HttpRequest` y la respuesta sobre el I/O nuevo, con la petición en una arena:
  - los parámetros, las cabeceras y el body como vistas;
  - el multipart en streaming;
  - la respuesta escrita directo al búfer de envío.
- **Las rutas:** solo la API de grupos; se quitan la API vieja (`http_route_*`) y THREADS para web.
- **Lo que hoy se configura por cerver** (límites, CORS, compresión, ETag, auth) se puede fijar por grupo y por
  endpoint, con defaults seguros.
- **Un cliente HTTP propio** (1.1, y 2 desde L7) sobre el mismo loop, que reemplaza a curl en los tests y los
  benchmarks y es la base de la auth asíncrona.
- **pycerver 2.0bN se rehace aquí:**
  - los handlers sin un `CFUNCTYPE` por petición;
  - las vistas expuestas como `memoryview`, sin copias.

#### 4.5.1 La primera parte (3.0b-12)

Las decisiones del usuario (2026-11-18): un rediseño completo de la API pública de HTTP, sin capa de compatibilidad;
un solo contexto por handler; todo HTTP con el prefijo `cerver_http_` menos WebSocket (que cambia en L9); las
constantes de las tablas X-macro se quedan; los handlers corren en el loop por default y un web cerver tiene un loop
por núcleo; el pool de hilos implícito es solo para lo que toca disco; curl se queda en los tests como oráculo.

- **El contexto** (`core/context.h`): `void handler (CerverHttpContext *context)`. Es el `HttpReceive` de siempre,
  que ahora vive en `src/` y que una aplicación solo alcanza por sus métodos. `CerverHttp`, `CerverHttpGroup` y
  `CerverHttpEndpoint` son handles: sus structs no se instalan.
- **La petición** (`requests/request.h`): `cerver_http_request_* (context, …)` devuelven vistas
  (`CerverHttpView`, terminadas en NUL y válidas hasta que la petición termina): el método, la ruta, el query, los
  parámetros, las cabeceras, el body, el JSON, los claims, las partes de multipart, la dirección del cliente y la
  del par, y la cabeza como la leyó el parser.
- **La respuesta** (`responses/response.h`): `cerver_http_response_* (context, …)` fijan el status y las cabeceras
  en el contexto y envían bytes, texto, JSON, un archivo, un video o un stream; `CerverHttpPrepared` es la respuesta
  que se arma una vez y se envía muchas, y las comunes se piden con `cerver_http_response_send_common ()`. Por
  dentro es una capa sobre el envío de la 3.0b-11: escribir la cabeza y un JSON en su lugar en la salida de la
  conexión (reservar y confirmar) es de la optimización (§4.5.3).
- **Las rutas:** solo grupos y endpoints; fuera `HttpRoute`, su traducción al árbol y las rutas de admin sobre
  ella. Las rutas de admin tienen su propio grupo raíz (`cerver_http_admin_set_path ()`).
- **Un web cerver siempre usa los event loops:** fuera el hilo por conexión de HTTP (THREADS y POLL siguen para los
  cervers que no son web). Las cabeceras por default de las respuestas son de cada cerver.
- **Las pruebas:** las suites, los pares, los ejemplos y los benchmarks sobre la API nueva; sin el eje `threads` en
  los scripts; `test/performance.sh` se queda con las asignaciones por petición.
- **Lo que pasa a la segunda parte:** los settings por grupo y por endpoint que faltan (las partes y el tamaño de
  los archivos, los timeouts de la petición y del envío, el nivel y el mínimo de la compresión, los orígenes de CORS,
  las llaves del JWT, los uploads; hoy un grupo o un endpoint fija su auth, su body máximo, CORS, ETag, la
  compresión y su pool), y quitar el receive suelto sin conexión de las pruebas de caja blanca y de los fuzzers.

#### 4.5.2 La segunda parte (3.0b-13)

Hecha (2026-11-18):

- **Los handlers asíncronos:** un handler difiere su respuesta (`cerver_http_context_defer ()`) y la completa
  después (`cerver_http_context_complete ()`), desde su loop o desde otro hilo, sin tener un hilo mientras espera;
  un stream escrito desde el loop pieza por pieza, con su aviso de «vaciado»
  (`cerver_http_response_stream_on_drained ()`). El request timeout acota la espera.
- **El cliente HTTP/1.1 propio** (`cerver/http/clients/client.h`) sobre el loop, dentro de un cerver y fuera de uno
  (con su propio loop y una forma bloqueante), con las conexiones conservadas por destino y por loop. El loop
  tiene «fuentes» (`EventSource`: un socket, un timer y lo que otros hilos le entregan) para lo que no es una
  conexión de su cerver, y puede existir sin cerver. Sin TLS hasta L8.
- **La auth asíncrona:** el handler de autenticación de un endpoint difiere su veredicto
  (`cerver_http_context_authentication_defer ()`) y la conexión lo espera sin un hilo;
  `cerver_http_context_authentication_request ()` lo pide a otro servicio con el cliente propio.
- **Multipart en streaming:** los handlers de partes de un endpoint o de un grupo (`CerverHttpPartHandlers`: el
  inicio, los datos, el fin) toman las partes mientras llegan; sin ellos cerver guarda los archivos. **El body de
  una petición multipart lo parsea un hilo de un pool**, un job por cada lectura de su loop: un event loop ya no
  escribe el disco.
- **De los settings por grupo y por endpoint** que la primera parte dejó: el tamaño máximo de archivo, las partes
  de multipart, y el mínimo y el nivel de la compresión. **Quedan pendientes** (para una beta posterior): el
  request timeout y el send timeout, los orígenes de CORS, las llaves y la validación del JWT, y los uploads.
- **Queda pendiente también:** quitar el receive suelto sin conexión de las pruebas de caja blanca y de los
  fuzzers, la segunda pasada de los headers instalados (los que solo usa la librería y las 8 funciones públicas
  con nombre viejo), y el `mkdir` del directorio de los uploads de una petición, que todavía corre en su loop.
- **pycerver `labs`** se rehace en su sesión, con la lista de lo que cambia para los bindings.

#### 4.5.3 LO — La optimización

Una beta dedicada, sin funciones nuevas (decisión del usuario, 2026-11-18): se mide todo y se decide la
implementación de máximo rendimiento. El 2026-11-23 el usuario la movió a la 3.0b-15: la 3.0b-14 cierra antes lo
que L5 dejó (§4.5.4), para medir sobre la API terminada; el 2026-12-02 pasó a la 3.0b-16, detrás de la sincronía
con el core de la 2.0 (§4.5.5), y el 2026-12-16 a la 3.0b-17, detrás de los arreglos (§4.5.6), cuando haya una
máquina dedicada para medir. El 2026-12-21 salió del periodo: la 3.0b-17 es L6a (§4.6), y la optimización va después
de L9 y de L7, que ya no la esperan (§4), con su número por definir; L8 sí la espera.

- **La holgura de las asignaciones por conexión** de `test/performance.sh` (el extra de 13 a 102 por 1 024
  requests, igual en GET, POST y bearer): se mide de dónde sale y se fija con su causa.

- Todo §4.4.2: lo que la 3.0b-11 dejó para medir, el costo por petición de su perfil, el pipeline de los pools, el
  reparto por CPU, el `send` zero-copy y los competidores.
- **De L5:** reservar y confirmar en la salida de la conexión (la cabeza y el body escritos en su lugar), las vistas
  sin la copia de la cabeza a la arena, y `sendfile ()` de un archivo frío fuera del loop.
- io_uring con conexiones de una sola petición, y WebSocket con io_uring a muchas conexiones.
- **Los checks de rendimiento de `test/performance.sh`** (los req/s contra la línea base, los loops contra los
  pools, io_uring contra epoll, keep-alive), que la 3.0b-12 quitó, se redefinen aquí; entre tanto solo se cuidan
  las asignaciones por petición.

#### 4.5.4 L5.1 — Lo que L5 dejó (3.0b-14)

Hecha (2026-11-23):

- **Los settings por grupo y por endpoint que faltaban,** cada uno heredado por su cuenta (`routes/settings.c`):
  - el request timeout y el send timeout;
  - los orígenes de CORS y del Origin de WebSocket;
  - la verificación del JWT (la llave, el máximo, la expiración, el leeway, `iss`, `sub` y `aud`);
  - los uploads (el directorio y sus dos generadores).
- **Las diferidas que nadie completa:**
  - al vencer el request timeout, o al terminar el drain, el loop contesta 503 (504 a una verificación) si nadie
    empezó la respuesta;
  - el «reclamo» atómico de la salida evita que se mezcle con lo que escribe quien completa;
  - `complete ()` regresa 1 y la petición termina entonces.
- **El paro sin resets:** `cerver_stop_request ()` deja de escuchar en todos los sockets a la vez, el del cerver y
  los `SO_REUSEPORT` de sus loops. Antes solo cerraba el primero, y los demás encolaban conexiones que se reseteaban
  cuando su loop terminaba. Un cliente que conecta durante el drain es rechazado y prueba otro servidor.
- **Los uploads:** el directorio de una petición lo nombra y lo crea el hilo del pool que parsea su body.
- **El cliente HTTP:** una caché de DNS por loop, y su `delete ()` espera el request timeout más largo.
- **La segunda pasada de los headers instalados:**
  - las 8 funciones con nombre viejo, con `cerver_http_`;
  - sin retornos `const`;
  - lo que exportan los headers de `src/`, `CERVER_PRIVATE`.
- **El core de la 1.9.1, y el diagnóstico de los arranques que fallan en el CI** (`cerver_start ()` registra su
  errno).

**Queda pendiente** (para una beta posterior):

- **Quitar el receive suelto sin conexión de las pruebas de caja blanca y de los fuzzers:** pide un arnés de loop de
  prueba.
- **Mover a `src/` los headers instalados que solo usa la librería:** `tree.h`, `core/http.h` y el paraguas
  incluyen `routes/{middleware,route,validator}.h` y `headers/fields.h`, cuyos tipos son de la API.
- **El cliente HTTP:** un límite de conexiones simultáneas por destino, y los pools de los loops nuevos de un cerver
  que rearranca con más loops.

#### 4.5.5 L5.2 — La sincronía con el core de la 2.0 (3.0b-15)

Hecha (2026-12-02):

- **El core de la 1.9.2, la 1.9.3 y la 1.9.4 de `core`** (el que la 2.0b-81 lleva): los barridos y el reloj de
  `test/faults/` (con las syscalls de `labs`), el drenado con un deadline para los hilos de las conexiones, los
  `ThreadGroup` monotónicos, las stats por paquete y con campos, la resync del receive, SHA-256 con ARMv8, las stats
  con atómicos, los setters que liberan lo que reemplazan, el receive de los polls sin socket, el scoreboard y los
  analizadores con seis supresiones.
- **Los puertos de las suites de HTTP** que se enciman en `test/bin/http` (las features de los pools, el disconnect
  del loop y de WebSocket).
- **La caché de DNS del cliente** pone primero la dirección que conectó.

**Quedó pendiente, y se hizo en la 3.0b-19 (§4.5.7):** en el drenado de `labs`, cada paso del event loop y de los
pools tomaba el timeout entero; solo los hilos de las conexiones tomaban lo que quedaba.

#### 4.5.6 L5.3 — Los arreglos (3.0b-16)

Hecha (2026-12-16):

- **El core de la 1.9.5 de `core`:** los archivos recibidos se abren con `O_EXCL`, otro número aleatorio mientras el
  nombre existe (en los files cervers y en los clientes), y la documentación de los bytes que quita el saneo de un
  filename.
- **El multipart sin truncar:** el valor de los headers de una parte, su filename y su valor crecen en la arena de
  la petición (`MultiPartHeaderValue`, `http_multi_part_text_append ()`), solo los limita el tamaño máximo de la
  petición; antes se cortaban en silencio en 255 bytes, y un `name` largo no encontraba su parte.
- **Los headers instalados que eran internos:** `core/custom.h` y `headers/header.h` pasan a `src/`;
  `cerver_http_header_print ()` queda `CERVER_PRIVATE`.
- **La prueba del corte de `disconnect.c` bajo valgrind** espera su respuesta tanto como el envío del cerver, como
  sus otros plazos; el rojo del CI de la 3.0b-14 y la 3.0b-15 en esa prueba no se reprodujo en local.

**Queda pendiente** (el backlog, para una beta posterior): los pools del cliente HTTP en los loops nuevos de
un cerver que rearranca (§4.5.4; hoy no es alcanzable: un cerver arranca una sola vez), y el arnés de loop de prueba
que quitaría el receive suelto (su piloto, el fuzzer `pipeline`). El drenado con un solo deadline y el límite de
conexiones por destino del cliente HTTP se hicieron en la 3.0b-19 (§4.5.7).

#### 4.5.7 L5.4 — El drenado y el tope del cliente (3.0b-19)

Hecha (2026-12-22):

- **`thpool_drain_until ()` de la 1.9.6 de `core`,** adelantada: sus dos commits, espejo de los de `core`. El resto
  de la 1.9.6 se sembró en la 3.0b-20 (§4.5.8).
- **El drenado con un solo deadline:** `cerver_set_drain_timeout ()` reparte un plazo entre los event loops, el
  thpool, los pools con nombre, las respuestas diferidas y los hilos de las conexiones; antes cada paso tomaba el
  timeout entero. Los últimos 2 s del plazo son del rechazo con 503 de lo que los loops están leyendo (la mitad de
  lo que queda, con un plazo de menos de unos 4 s): antes empezaba al vencer el timeout, con 2 s más. La segunda
  pasada reparte igual su `CERVER_DRAIN_GRACE_TIMEOUT` entre sus pasos.
- **Las peticiones estacionadas de un loop cuyos pools ya cerraron** terminan con 503 en lugar de esperar un lugar
  que no llega: era la diferida abandonada de la segunda pasada (§4.5.5).
- **La rueda de timers:** quitar, desde el callback de un timer, otro timer que venció en la misma pasada ya no deja
  memoria liberada en la lista de la pasada (`EventTimer::expiring`, `EventWheel::expired`). El defecto estaba en la
  3.0b-16.
- **El accept con io_uring:** pedirlo otra vez limpia el `stopped` de su handle, y un accept que el backend terminó
  solo (sin `IORING_CQE_F_MORE`) se vuelve a pedir (`event_loop_accept_keep ()`).
- **Un loop que vuelve atrasado** mira su backend antes de vencer sus timers (hasta 64 miradas sin dormir,
  `event_loop_ready_look ()`), y da antes los lugares que sus pools liberaron: una petición cuyos bytes ya habían
  llegado, o que esperaba un pool con lugar, ya no recibe 408 ni 503, aunque su plazo absoluto haya
  pasado con el loop atrasado; la que sigue incompleta después de las miradas vence como antes, y una respuesta o
  un veredicto diferidos siguen venciendo con el `request_timeout` de su petición.
- **El tope de conexiones por destino del cliente HTTP,** con su cola: `cerver_http_client_set_max_connections ()`,
  `cerver_http_client_set_max_waiting ()`, `cerver_http_client_get_waited ()` y `CERVER_HTTP_CLIENT_ERROR_LIMIT`.
  Por destino y por loop; el tiempo de la petición cuenta mientras espera su lugar.
- **Dos arreglos del cliente HTTP:** una petición cuya conexión no se podía crear después de resolver su nombre no
  se liberaba, y la conexión nueva de una petición reenviada no se conservaba cuando se
  había leído el fin de la que estaba conservada.

**Queda pendiente:** quitar el tope del cliente (volver a 0) con peticiones en cola deja pasar a las nuevas por
delante, y el host del destino no se normaliza a minúsculas (los dos, documentados en el header); no hay prueba del
lugar tomado durante una búsqueda de nombre que vence antes de que su hilo regrese.

#### 4.5.8 L5.5 — Los listeners en los loops y las rutas por puerto (3.0b-20)

Hecha (2026-12-23):

- **El resto de la 1.9.6 de `core`,** espejo de sus commits: los listeners de un cerver (`cerver_listener_add ()`), sus
  conexiones en las estadísticas y el saneo de un filename en una pasada. Su arreglo de las carreras de las pruebas
  ya estaba en la línea desde la 3.0b-17.
- **Los listeners en los event loops:** cada loop abre su propio socket en la dirección de cada listener, con
  `SO_REUSEPORT`, y el kernel reparte las conexiones de un puerto entre los loops. `cerver_http_context_listener ()`
  dice el listener de una petición.
- **Los turnos en el límite de conexiones:** cuando se liberan lugares, el socket que un loop pide primero cambia cada
  vez que el límite los detuvo.
- **Las rutas de un listener:** `cerver_http_group_set_listener ()` y `cerver_http_endpoint_set_listener ()`. En los
  demás listeners esas rutas no existen: ni el `Allow`, ni los preflights de CORS, ni el archivo estático de su path las
  delatan. Las mismas de `http` (2.0b-83); el setter de un endpoint solo está en esta línea.
- **El `Location` del 308 de la diagonal final se reserva con el tamaño de su url y su query.** Si no hay memoria para
  él, o no cabe en los 16 KiB de los headers de una respuesta, se contesta 500.

**Queda pendiente** (el backlog): los errores de compilación de las rutas no se limpian al agregar después el listener
que faltaba, y una ruta de otro listener que se queda sin memoria para sus parámetros llega al catch all en lugar de
contestar 500.

### 4.6 L6 — SHA-1, SHA-256, base64 y deflate propios

**L6a, hecho en la 3.0b-17:**

- **SHA-1 y SHA-256 propios** (FIPS 180-4), en `cerver/crypto/` (`hash.c`, `sha1.c`, `sha256.c`): en una llamada o
  por partes, con el kernel escalar o con las instrucciones SHA del procesador (las extensiones de x86_64, las de
  ARMv8), elegido al primer uso. SHA-1 solo para el accept de WebSocket (RFC 6455), SHA-256 para los lobbies; los ids
  de sesión usan `cerver_crypto_hex ()`. Los vectores del NIST (CAVP) en `test/conformance/hash.c` y OpenSSL como
  oráculo en `test/fuzz/differential/hash.c`. Se quitaron `utils/sha256.c` (sha-2) y el SHA-1 del proveedor.
- **base64 y base64url propios** (RFC 4648), en `utils/base64.c`: el escalar, que valida y termina, y los vectores
  (AVX2, NEON), que solo toman grupos completos. Los dos son canónicos estrictos, como el base64url de la 2.0b-67;
  fuzz diferencial contra OpenSSL y contra el base64 de la 3.0b-16. Se quitó el código de fastbase64.
- Se cerró por corrección: la velocidad se midió solo como referencia (`benchmarks/competitors/`), y lo que falte
  contra aklomp y simdutf es de LO.

**L6b, hecho en la 3.0b-18:**
- **Inflate y deflate propios (RFC 1951)**, con gzip (RFC 1952) y su CRC-32, en `include/cerver/compression/` y
  `src/cerver/compression/`, públicos y en streaming: `cerver_inflate_*`, `cerver_deflate_*`, `cerver_gzip_*`.
  - El inflate lee en cualquier partición de su entrada y de su salida, con su ventana (2^8 a 2^15) y con un
    **límite de salida contra las bombas**: nunca escribe un byte más.
  - El deflate tiene los niveles 0 a 9 (0 sin comprimir, 1 a 3 con la primera coincidencia, 4 a 9 esperando una
    mejor), la ventana de 2^8 a 2^15, el nivel de memoria y los flushes `SYNC` y `FINISH`.
- **Las respuestas con gzip y permessage-deflate (RFC 7692) lo usan en todo build**; `ZLIB=1` pone zlib en su
  lugar. Cada conexión tiene su ventana y su contexto, del tamaño que se acordó, y un **presupuesto** de memoria
  (`http_web_socket_deflate_budget_*`): al llenarse, el servidor responde con los parámetros que menos memoria
  toman y después declina la extensión.
- **Las pruebas:** las unitarias (`test/bin/compression`, con cada rechazo del formato y cada partición), las fallas
  de memoria (`test/faults/compression.c`), los fuzzers `inflate`, `deflate`, `gzip` y `differential-deflate`
  (contra zlib, en las dos direcciones), los mutantes y autobahn con sus casos 12.x y 13.x, con los dos backends.
- Se cerró por corrección: la velocidad queda para LO.

**L6, lo que falta:**
- **Contra quién:** zlib, zlib-ng y libdeflate (LO), con el código en una tabla de dos niveles, SIMD y un CRC-32
  más rápido.
- La descompresión de los requests con `Content-Encoding: gzip` y de las respuestas del cliente HTTP, y la
  degradación por presupuesto en el cliente de WebSocket.
- **Al cerrar LO:** zlib deja de ser una opción del build. Las filas de sha-2 y de fastbase64 ya salieron de
  `thirdparty.md` (3.0b-17). **Queda la revisión de origen de todo el árbol** (§3): al auditar la 3.0b-17 se encontró que
  `threads/bsem.c` viene de C-Thread-Pool (MIT) y que su aviso se había quitado en 2020; ya está en `thirdparty.md`.
  Se revisaron con la historia `threads/thpool.c` (vino de C-Thread-Pool y hoy está reescrito) y `collections/avl.c`
  y `collections/htab.c` (su origen no se pudo determinar; del árbol AVL sigue parte del código inicial). Falta el
  resto del árbol.
- **Contra quién**, también: el base64 de aklomp y el de simdutf; el SHA del proveedor.

### 4.7 L7 — HPACK y HTTP/2

- HPACK (RFC 7541) con Huffman, y frames y streams (RFC 9113) sobre L4.
- Las prioridades de RFC 9218 y WebSocket sobre h2 (RFC 8441).
- **Las defensas:** rapid reset, CONTINUATION flood, la bomba de HPACK, los floods de PING y SETTINGS.
- Lo que `nightly` haga en F9a se reusa si ya está publicado.
- **Las pruebas:** h2spec, fuzz de frames y de HPACK, fuzz diferencial de HPACK contra nghttp2 en la imagen de fuzz.

**Entregado en la 3.0b-22 (L7a), el servidor de HTTP/2 en los event loops:**

- `http/http2/` es propio, sin nada de un puente a HTTP/1.1: Huffman (`huffman.c`), HPACK (`hpack.c`), los frames
  (`frame.c`), los estados y las ventanas de un stream (`stream.c`), las reglas de los campos (`headers.c`), la
  petición y la respuesta (`request.c`, `response.c`), los turnos de la salida (`output.c`), los límites (`abuse.c`)
  y la conexión (`connection.c`).
- Se pide con `cerver_http_set_http2 ()`, apagado por default: texto claro con prior knowledge, en el mismo puerto que
  HTTP/1.1. Sus ajustes y sus contadores son `Http2Settings` y `Http2Stats`.
- Un stream es un `HttpConnection` sin socket, con los estados, los plazos, los pools y las respuestas (diferidas,
  por piezas y de archivos) de una conexión; la que lo lleva solo lee, reparte y manda. Los handlers no cambian.
- El apagado avisa con un GOAWAY, espera la respuesta de un PING y manda el último stream que atendió.
- Las defensas se cuentan por ventana de tiempo: los streams reseteados, los frames de control, los frames vacíos y
  los WINDOW_UPDATE de más. El bloque de cabeceras tiene un límite de bytes y uno de tiempo.
- Las pruebas: `test/bin/http2`, los faults, los fuzzers `hpack`, `http2` y `nghttp2` (el diferencial de HPACK), y
  `test/http2/run.sh`, que corre h2spec, nghttp, h2load, curl y el `h2` de Python en la imagen de `Dockerfile.http2`.
  h2spec pasa completo salvo el caso 2 de la 3.5, a propósito (`incompatibilities.md`).

**Entregado en la 3.0b-23, los arreglos de L7a y lo que sus pruebas no cubrían:**

- Un archivo que se acorta mientras se manda solo resetea su stream: el frame que ya salió se completa con ceros.
- El plazo de las cabeceras también cubre un frame que no llegó completo, salvo el DATA de un body que se está
  recibiendo, que tiene los plazos de su petición. Los streams de una conexión que falla terminan en ese momento.
- El Close de un WebSocket se contesta después de que sus handlers toman los mensajes que llegaron antes.
- Un multipart sin su último boundary recibe 400, y una petición sin memoria para sus valores recibe 500.
- El fuzzer `stream`, que alimenta una conexión entera; los cortes por stream en `test/disconnect.sh`; `loop.c`, que
  mueve el reloj del loop; las pruebas de los eventos y errores de un cerver, y las de memoria de una petición.
- `scheduled.yml` corre `test/http2/run.sh`.

**Entregado en la 3.0b-25 (L7b), las prioridades, los WebSockets de un stream y la parte del pool:**

- Las respuestas de una conexión salen por su prioridad (RFC 9218): el header `priority`, los frames PRIORITY_UPDATE y
  lo que decidan el endpoint, su grupo o la respuesta. Una conexión sin ninguna señal conserva los turnos de un frame.
- Un WebSocket también es un stream (RFC 8441), con los mismos handlers y ajustes. Lo que el WebSocket hacía con su
  socket pasa por una tabla de operaciones (`websockets/transport.h`), y un stream es la otra implementación.
- Las conexiones que esperan un lugar en un pool toman turnos, y la que ya tiene su parte de los hilos
  (`Http2Settings::pool_share`, la mitad por default) va después de las demás.
- Una respuesta que espera su turno tiene otra vez su send timeout, con un tope; la que no sale se resetea con `CANCEL`.
- Las pruebas: `priority.c`, `scheduler.c`, `tunnel.c` y `events/turns.c`; el fuzzer `priority`, y el de conexiones con
  túneles; autobahn sobre HTTP/2, 517 de 517; y un cliente ajeno, el `h2` de Python.

**Entregado en la 3.0b-26 (L7c), el cliente de HTTP/2 en texto claro:**

- `cerver_http_client_set_http2 ()`, por cliente y apagado por default, con prior knowledge: muchas peticiones por
  conexión, con su control de flujo, sus plazos y sus topes de siempre. Con la conexión llena abre otra, hasta
  `cerver_http_client_set_max_connections ()`; después, las peticiones esperan.
- Lo que el servidor dice que no procesó (GOAWAY o `REFUSED_STREAM`) se repite solo, hasta 3 veces, o hasta 128 si
  cada conexión procesa algo, y también lo que no llegó a salir del cliente; lo demás no se repite nunca. Tras un
  cierre temprano, las conexiones siguientes empiezan con pocas peticiones y suben con cada respuesta.
- El fuzzer `session`, los bytes que un servidor le manda a una sesión con peticiones abiertas.
- Quedan: HTTP/2 sobre TLS en el cliente (con el TLS del cliente), y la cancelación pública de una petición. Con
  varios servidores detrás de un balanceador, lo aprendido de uno que cierra pronto lo borra una respuesta de otro.

HTTP/2 sobre TLS llegó en el servidor con L8a.

### 4.8 L8 — TLS

- TLS 1.2 mínimo y 1.3 (RFC 9325) con el proveedor, con SNI, ALPN (h2 y http/1.1), mTLS y recarga sin reinicio.
- Sobre el ring: los handshakes en el loop, y kTLS para que el kernel cifre los envíos y `send` zero-copy siga
  funcionando.
- Lo que `nightly` diseñó en F8 se reusa.

**Entregado en la 3.0b-24, L8a:**

- TLS en los event loops de un web cerver, con epoll y con io_uring, para HTTP/1.1, HTTP/2 (`h2` por ALPN) y
  WebSocket (`wss`). El loop hace el handshake y cifra; la sesión lee y escribe en la memoria de cerver
  (`src/cerver/tls/`), y el proveedor nunca toca el socket.
- Los settings, la recarga de los certificados sin reinicio (por llamada, señal o inotify), OCSP, las llaves en un
  key store, y el TLS propio de cada listener.
- Lo que HTTP ve: `HttpRequest.tls`, el certificado del cliente por grupo y por endpoint, el 425 del early data, el
  421 de HTTP/2, el redirect a https y HSTS.
- Las pruebas: `test/bin/tls`, `test/http/secure.c` y `test/http/tls.c`, los faults, los fuzzers `tls` y `secure`, y
  Autobahn sobre `wss`.

**Entregado en la 3.0b-28, L8b:**

- TLS en los cervers CUSTOM y FILES, con POLL y con THREADS, también en las conexiones on hold y en un listener con su
  propio TLS. El handshake corre en hilos aparte, y los eventos de la aplicación en un thpool.
- TLS en el cliente TCP, con `client_set_tls ()`.
- Las pruebas: `test/tls/blocking.c`, `test/tls/served.c` y `test/tls/client.c`.

**Lo que queda de L8:** kTLS, el TLS de los lobbies, del balanceador y de los admins, el de los clientes HTTP y `wss://`,
y cortar al terminar las conexiones que no han mandado nada.

### 4.9 L9 — WebSocket sobre el I/O nuevo

- El protocolo y el cliente de F6a y la 2.1b-13, sin un hilo por conexión.
- La cola de salida acotada, escrita por el loop, con backpressure (A5 de la revisión de la 2.1b-10: `on_drain`, el
  tamaño encolado, la política de desborde).
- El deflate propio de L6.
- Autobahn 517 de 517 en servidor y cliente, en io_uring y en epoll.

**Entregado en la 3.0b-21:**

- Una conexión es una fuente de su event loop (`http/websockets/loop.c`): lee de a una operación, sus plazos van en
  la rueda del loop y su fin avanza solo en su loop. El cliente (`connect.c`, `client.c`) vive en los loops de su
  cerver o en uno compartido, con `connect ()` asíncrono; solo la búsqueda de direcciones sale a un hilo.
- La cola de salida (`output.c`) es de 2^20 bytes por default; un envío nunca espera y regresa `QUEUED`,
  `BACKPRESSURE`, `REJECTED`, `CLOSED`, `FAILED` o `BUSY`; el desborde rechaza o cierra con 1008; `on_drain ()`
  avisa cuando la cola quedó sin datos; los frames de control tienen una reserva de 1024 bytes.
- Los handlers corren donde las peticiones de su endpoint (`events.c`): en el loop por default, con 32 eventos de
  una lectura por turno, o en el pool del endpoint, un job a la vez y en orden, con lotes de hasta 1 MB.
- La memoria de la compresión de un cerver tiene un presupuesto (`cerver_http_set_web_socket_compression_memory ()`).
- Los nombres llevan el prefijo `cerver_http_`, sin alias (`incompatibilities.md`).

**Lo medido** (`benchmarks/messages`, un mensaje y su eco; contenedor de 4 CPU, epoll, `TYPE=test`, 2 loops; medias
de tres rondas en mensajes por segundo, contra el hilo por conexión de la 3.0b-16):

| Carga | 3.0b-16 | 3.0b-21 en el loop | 3.0b-21 en el pool |
|---|---|---|---|
| 64 bytes, 64 conexiones | 176 098 | 266 075 | 158 163 |
| 16 KB, 64 conexiones | 103 963 | 149 004 | 95 658 |
| 64 bytes, 1 conexión | 52 970 | 54 638 | 27 322 |
| 16 KB, 1 conexión | 32 223 | 43 769 | 22 567 |

- Con una conexión las rondas varían hasta 40 % entre sí: en el loop solo se afirma que no es más lento.
- En el pool cada mensaje va del loop a un hilo y regresa: es lo que cuesta, y lo que LO debe bajar.
- Con un handler lento (300 µs por mensaje) y una conexión que inunda, otra conexión del mismo loop espera 19 ms,
  lo mismo que con HTTP/1.1; sin el tope de eventos por turno esperaba 621 ms.
- La guarda de asignaciones de `test/performance.sh` mide con 8192 mensajes por conexión: en modo pool hay unas 100
  asignaciones al arrancar (el caché por hilo del reciclador), que no crecen con los mensajes.

**Lo que queda** (backlog de `labs`): el costo del modo pool con una conexión, el envío vectorizado y la política de
descartar lo viejo (LO); `wss://` (L8); un soak de 4 horas.

### 4.10 macOS

**Fuera del roadmap** (decisión del 2026-11-18): la 3.0 es específica de Linux. No hay kqueue detrás de la
abstracción del loop, ni `libcerver.dylib`, ni jobs de `macos-latest`; lo que hoy es de Linux (`sendfile`, `prctl`,
`MSG_NOSIGNAL`, io_uring, epoll) se usa sin una capa de compatibilidad.

---

## 5. Los competidores y cómo se mide

**Las métricas,** todas en cada comparación:

- throughput;
- latencia (p50, p99 y p99.9);
- memoria (RSS en régimen, por conexión);
- asignaciones por petición o por documento;
- el tiempo de arranque.

**Las arquitecturas:**

- x86_64 con AVX2, y AVX-512 cuando la máquina lo tenga;
- arm64 con NEON.

Cada módulo con SIMD se mide también con su versión escalar.

**Los competidores:**

| Qué | Contra quién |
|---|---|
| JSON | yyjson, simdjson, RapidJSON, Jansson |
| El parser HTTP/1.1 | picohttpparser, llhttp |
| JWT | l8w8jwt, libjwt, jwt-cpp |
| deflate | zlib, zlib-ng, libdeflate |
| base64 y SHA | aklomp/base64, simdutf; el SHA del proveedor |
| HPACK | nghttp2 |
| El servidor completo | h2o, nginx, Drogon, fasthttp, actix-web; las pruebas plaintext y JSON de TechEmpower |
| Desde Python | granian, uvicorn, socketify |

**El método:**

- `benchmarks/competitors/` compila a cada competidor desde su fuente en una versión fija (la última estable al
  crearlo), anotada en `Dockerfile.competitors` y en cada archivo de resultados;
- los mismos datos de entrada para todos (los corpus de JSON y de peticiones van en el repo, generados, sin datos de
  nadie);
- varias corridas, con la mediana y la dispersión;
- **la medición oficial es en una máquina dedicada** (una VM sin otra carga, con CPUs fijas); la Mac sirve para
  desarrollar, no para decidir;
- los resultados de cada beta se guardan en `benchmarks/competitors/results/` con la arquitectura, la máquina y la
  versión.

**Publicar** (TechEmpower u otros) es una decisión aparte, cuando la 3.0 se acerque a su meta.

---

## 6. El gate de `labs`

**El de `nightly`** (§5 de su roadmap):

- gcc con los 4 TYPEs, g++ y clang;
- unit con ASan + UBSan, TSan y valgrind;
- los pares de integración × 4 variantes en IPv4 y `::1`;
- `disconnect.sh` y nginx;
- fuzz de 30 min por target nuevo;
- el flaky hunter de 200 repeticiones en las suites que tocan lo nuevo;
- autobahn en servidor y cliente (normal, ASan + UBSan y TSan);
- `performance.sh`.

**Más:**

- **Fuzz diferencial** de cada módulo propio contra el que reemplaza (o una referencia instalada en la imagen de
  fuzz).
- **Las suites de conformidad** del módulo (§2).
- **Mutantes** de cada módulo: cada arreglo y cada regla de seguridad tiene un test que lo mata.
- **La inyección de fallos** (`test/faults.c` y, desde L4, las syscalls del ring).
- **El benchmark como gate:** un módulo no entra si pierde contra el que reemplaza en alguna métrica de §5 (con la
  dispersión medida); `benchmarks/competitors/results/` guarda la evidencia.
- **Desde L4:** los pares en io_uring y en epoll, y un soak de 4 h con una aplicación real.

**La validación con aplicaciones reales** es fuera de este repositorio, con una imagen de `labs` y sus bindings, y
nunca en producción.

---

## 7. Los workflows

- **`pre-release.yml` y `beta.yml`** corren en cualquier rama `'*beta'`. Su bloque `case` suma:
  - `labs-beta) title=Labs Beta; moving=labs-beta`;
  - siempre `ermiry/cerver:<version.txt>` (3.0b-N);
  - el tag móvil `:labs-beta`.
- **`build.yml`:** en un push a `labs` construye `ermiry/cerver:labs` y `:labs-YYYYMMDD`, sin publicar.
- **`scheduled.yml`:**
  - el gate largo de `labs`, con `workflow_dispatch`;
  - el despachador de `master` suma `labs` a su matriz con el siguiente release a `master`;
  - hasta entonces se lanza a mano.
- **`test.yml`:**
  - desde L0, el job de los tests con fallos inyectados;
  - desde L1, los de conformidad;
  - el arnés de competidores no corre en el CI de los PRs: sus cifras solo valen en la máquina oficial.

---

## 8. La sincronía con las otras líneas

- **Sin merges, en ninguna dirección.** `http` sigue mergeándose en `nightly`, pero `labs` no recibe merges ni los da.
- **De `nightly` a `labs`:**
  - al principio de cada beta de `labs` se portan a mano los arreglos de `nightly` en el código que `labs` todavía
    comparte;
  - lo que `labs` ya reemplazó no recibe ports, pero el arreglo se revisa contra el código nuevo y, si aplica, su
    test entra a la suite;
  - desde la 3.0b-2 las rutas de `labs` son otras: cada archivo se traduce con la tabla de §11;
  - el port no tiene beta propia, salvo cuando es grande: la 3.0b-5 (F3, F4 y F5) y la 3.0b-10 (F4b, la 2.1b-20 y
    con ella el Release 1.9 y la 2.0b-77).
- **De `labs` a `nightly`:**
  - un módulo propio **madura** cuando pasa el gate de `labs` y no pierde en ninguna métrica contra el que
    reemplaza;
  - entonces se puede portar a mano a `nightly` como opción (un flag de build o un setter), con su plan aprobado, y
    llegar a la 2.x por el camino normal;
  - la 3.0 no espera a que eso pase.
- **pycerver:**
  - la rama `labs` de py-cerver (versiones 2.0bN, solo tags de GitHub, sin PyPI) acompaña a cada beta que cambia
    la API;
  - la rama `work` sigue con la 1.x, para cerver 2.x.

---

## 9. Riesgos

- **io_uring y Docker:** el perfil seccomp por default bloquea sus syscalls. Las imágenes de test llevan un perfil
  propio, y el respaldo epoll evita que una aplicación no arranque.
- **Cuatro líneas a la vez:** los ports a mano cuestan; `labs` solo recibe los arreglos del código que todavía
  comparte.
- **La medición:** una cifra suelta no decide nada. Una comparación sin la máquina oficial, sin varias corridas o sin
  la dispersión no cuenta como evidencia.
- **El alcance:** cada fase con su plan, su gate y su beta; lo que no es de la meta (game, otros protocolos) espera a
  una 3.x.
- **La seguridad de lo propio:** un parser nuevo trae bugs nuevos. Por eso el fuzz diferencial, las suites de
  smuggling y los mutantes son condición de entrada, no un extra.

---

## 10. Convenciones

- Las de `CLAUDE.md`:
  - el estilo de cerver;
  - constantes con nombre;
  - ramas cortas en funciones static;
  - nombres completos, sin abreviaturas;
  - archivos de una sola palabra;
  - carpetas en plural;
  - todo `.h` / `.c` tocado termina con salto de línea.
- **Cada bug se arregla con su test**, visto fallar contra una copia de la beta anterior.
- **Los defaults nuevos son potencias de 2.**
- **Cada ruptura de API o de ABI** va a `incompatibilities.md` con la beta que la trae.
- **El prefijo `cerver_`** es la regla de todos los símbolos públicos, aplicada por módulo: los que se reescriben
  (JSON, JWT, parser, request, response) nacen con él en su fase; los estables lo toman en su propia beta, con sus
  archivos renombrados sin abreviaturas a la vez.
- **Ningún archivo nombra ni copia nada de aplicaciones o servicios externos:** rutas, datos y configuraciones
  sintéticos.

---

## 11. Las rutas de la 3.0b-2

**Para los ports** desde `nightly` (y hacia la 1.9b-3 de `core`). Cada fila vale para `include/cerver/` (`.h`) y para
`src/cerver/` (`.c`); «partido» quiere decir que el archivo se divide en las partes que se nombran, con las regiones
de antes entre paréntesis. Un arreglo de `nightly` en una función se porta a la parte que tiene su región.

**El core:**

| Antes | Después |
|---|---|
| `cerver` | `core/`: `cerver` (main, create), `types` (global, types), `info`, `data` (stats, requests), `handler` (handlers), `start` (init, start), `update`, `end`, `report`, `serialization`; `cerver.h` queda como el paraguas |
| `admin` | `admin/`: `admin` (admin), `cerver` (main), `stats`, `lifecycle` (start, end), `handler`, `poll` |
| `auth` | `auth/`: `auth` (errors, data, method, auth), `hold` (handler, connections, poll de *on hold*) |
| `sessions` | `auth/sessions` |
| `balancer` | `load/`: `balancer` (types, main), `stats`, `service` (services), `events`, `start`, `route`, `end` |
| `client` | `client/`: `client` (main, stats, recycle, client), `events` (events, errors), `connect` (connect, start, end), `requests` (requests, files), `handler` |
| `connection` | `connection/`: `connection` (states, main, setters), `stats`, `recycle`, `data` (auth data, datagram token), `lifecycle` (init, connect, reconnect, start), `end` (stop, reset, end, drop), `registry` (lookups, registers), `update` (receive, update thread), `send` |
| `files` | `files/`: `files` (main), `cerver`, `images`, `send`, `receive` |
| `handler`, `receive`, `events`, `errors` | `handler/` |
| `network`, `socket`, `udp` | `network/` |
| `packets` | `packets/`: `packets` (packets, recycle), `header` (protocol, version, types, header) |
| `serializer` | `packets/serializer` |
| `system`, `timer`, `input` | `system/` |
| `version` | `version` (sigue arriba) |
| `config` | sin cambio |
| `game/gametype` | `game/types` |
| `collections/`, `crypto/`, `threads/`, `types/`, `utils/` | sin cambio |

**HTTP:**

| Antes | Después |
|---|---|
| `http/http` | `http/core/`: `http` (main, http), `pairs` (kvp, query pairs), `public`, `routes`, `uploads`, `limits`, `settings` (headers, proxies, origins, data, responses), `stats`, `admin` (admin, junto con el `admin.c` de antes), `callbacks` (parser), `forms` (mpart), `handler`, `upgrade` (websocket); la región `auth` fue a `http/security/auth.c`; `http/http.h` queda como el paraguas |
| `http/custom`, `http/metrics`, `http/utils` | `http/core/` |
| `http/access`, `http/recycle` | `http/core/`, internos en `src/` |
| `http/admin` (interno) | `http/core/admin.c`, sus declaraciones en `src/cerver/http/core/internal.h` |
| `http/headers` | `http/headers/`: `fields` (la lista `HttpHeaders`), `types` (el mapa de los headers), `header` (`HttpHeader`), `buffer` (la búsqueda en un header compilado) |
| `http/request`, `http/method`, `http/url`, `http/multipart`, `http/content` | `http/requests/` |
| `http/response`, `http/status`, `http/stream`, `http/compression`, `http/conditional`, `http/date` | `http/responses/` |
| `http/tree`, `http/route`, `http/middleware`, `http/validator` | `http/routes/` |
| `http/compatibility` | `http/routes/compatibility`, interno en `src/` |
| `http/auth`, `http/origin`, `http/proxy` | `http/security/` |
| `http/json/`, `http/jwt/`, `http/parser/`, `http/websockets/` | sin cambio |

**Los nombres:** cada función con `_by_` pasa a `_with_` (43, la lista en `incompatibilities.md`).

**Los tests:**

| Antes | Después | Binario |
|---|---|---|
| `test/connection.c` | `test/connection/` | `test/bin/connection` |
| `test/network.c`, `test/socket.c`, `test/udp.c` | `test/network/` | `test/bin/network` |
| `test/packets.c` | `test/packets/` | `test/bin/packets` |
| `test/receive.c` | `test/handler/` | `test/bin/handler` |
| `test/system.c` | `test/system/` | `test/bin/system` |
| `test/files.c` | `test/files/` | `test/bin/files` |
| `test/balancer.c`, `test/routing.c` | `test/load/` | `test/bin/load` |
| `test/handler/{cerver,client}.c` (el par) | `test/cerver/handler.c`, `test/client/handler.c` | el par `cerver/handler` |
| `test/http/*.c` | `test/http/{core, headers, requests, responses, routes, security}/` por su módulo | `test/bin/http` |

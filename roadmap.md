# cerver — Roadmap

> El plan de trabajo principal para llevar cerver de la versión `2.0b-56` a un framework capaz de competir en las
> grandes ligas.
>
> | | |
> |---|---|
> | **Fecha** | 2026-11-04; el estado (§3), al día con la 2.0b-78 (2026-11-19) |
> | **Rama base** | `http`: desde el tag `2.0b-56`; hoy la 2.0b-78 |
> | **Contexto** | el documento de contexto del módulo, fuera de este repositorio (el estado del módulo, las fases, las versiones y el 502 de un servicio de producción) |
> | **Alcance** | cerver, pycerver, la imagen devel de los servicios y los servicios de validación (los servicios que usan cerver) |

Las citas `archivo:línea` son relativas a `src/cerver/` salvo que se indique otra cosa, y corresponden al estado de la rama
`http` el 2026-11-04. Hay que re-verificarlas antes de tocar cada zona, porque cada fase mueve las líneas.

---

## 1. Visión y principios

cerver nació para ser un framework **ligero, enfocado al máximo rendimiento y que se pueda personalizar** según las
necesidades de cada servidor. La meta es competir con h2o, drogon, nginx-unit o los servidores sobre libuv o
libevent, y ser mejor que ellos en su nicho: un núcleo C pequeño que también se pueda usar desde Python (pycerver).

Principios que guían cada fase:

1. **Correcto antes que rápido.** Un framework rápido que pierde bodies o resetea conexiones no compite. Las Fases
   0–2 arreglan lo que hoy falla.
2. **Cero copias y cero asignaciones en el camino caliente.** Hoy cada petición hace unos 15 `malloc` (§4.2).
3. **Nada de perillas de correctitud.** Ningún valor de configuración debe decidir si un body llega bien.
   `CERVER_RECEIVE_BUFFER_SIZE` debe ser solo una perilla de rendimiento.
4. **Límites explícitos y backpressure.** Todo recurso tiene un máximo configurable, y al llenarse se rechaza con un
   código claro (413, 431, 503), en lugar de crecer sin límite.
5. **Todo configurable, medible y probado.** Cada bug arreglado lleva su test. Cada fase cierra con una validación
   real en test (§6).
6. **Sin dependencias nuevas.** Las únicas siguen siendo pthreads, OpenSSL y libm.
7. **C11 y C++11.** El código debe compilar con gcc y g++ (`compile.sh`), así que los atómicos se escriben con
   `__atomic_*`, no con `<stdatomic.h>`.

## 2. Necesidades del sistema que fijan la prioridad

cerver sostiene los servicios de producción que lo usan por pycerver (ctypes sobre `/usr/local/lib/libcerver.so`).
Todos los servicios se configuran igual: `cerver_create_web`, `cerver_set_receive_buffer_size`,
`cerver_set_thpool_n_threads`, `cerver_set_handler_type (THREADS)`, `cerver_set_reusable_address_flags`, uploads a
`/var/uploads` (tmpfs) y el árbol de rutas con auth custom (una librería de auth de los servicios).

| Servicio | Tráfico | Lo que exige a cerver |
|---|---|---|
| **Un servicio de fotos** (2 réplicas, 32 hilos / cola 64) | Multipart de fotos (1–6 JPEG de 21–44 KB por subida). Meta: 3.5 subidas/s en el pico de 4 h, 7/s de holgura, `breakpoint` hasta 28/s | multipart confiable, nada de RST bajo concurrencia, poca latencia de cerver (el GIL ya serializa a los 32 hilos) |
| **Un servicio de encuestas** (16 hilos / cola 32, **buffer 16384**) | Las respuestas de las encuestas: `/upload` de un solo envío, o por chunks `/upload/start` → `/chunk` → `/end`. Una encuesta abandonada deja ~20 MB | bodies grandes y multipart con muchas partes. Es el servicio con el buffer más grande "porque así funciona" |
| **Un proxy de inferencia** (2 réplicas, **64 hilos / cola 128**) | Reenvía el multipart del cliente a los servidores de inferencia, con timeouts de hasta 180 s | hilos ocupados mucho tiempo: el pool se agota y entonces cerver crea hilos desprendidos sin límite (§4.3) |
| nginx 1.31.6 delante de todos | HTTP/1.1 hacia los upstreams, **reutiliza conexiones**. `client_max_body_size` de 16M (fotos) y 64M (encuestas) | `Connection: close` correcto hoy, keep-alive real mañana |

**La configuración de `CERVER_RECEIVE_BUFFER_SIZE` / `CERVER_POOL_THREADS` / `CERVER_CONNECTION_QUEUE`** en los
servicios que usan cerver:

| Despliegue | Servicios | Buffer / hilos / cola |
|---|---|---|
| producción | la mayoría | 8192 / 8 / 8 |
| | los de encuestas | 16384 / 16 / 32 |
| | los de exportaciones | 16384 / 4 / 8 |
| | los de auth, imágenes y resultados | 8192 / 32 / 64 |
| | otros dos | 8192 / 32 / 32 |
| test | todos | 8192 / 4 / 4 |
| dev y devel | todos | 4096 / 4 / 4 |
| producción | el de fotos | 8192 / 32 / 64 |
| producción | el proxy de inferencia | 8192 / 64 / 128 |
| | otro de encuestas | 16384 / 16 / 32 |
| | uno de visión | 16384 / 8 / 8 |
| | uno de reconocimiento | 4096 / 8–16 / igual |
| las suites | todas | 4096 / 4 / 4 |

- Un commit de los servicios (2022-11-23, "Refactored production services custom receive buffer size") subió 31
  servicios de 4096 a 8192 y uno a 16384, sin dejar razón escrita.
- **La razón real está en §4.1.** No existe un valor correcto: el bug depende de dónde se parte la petición entre
  `recv ()`, y eso lo decide la red, no el buffer.

**Problemas de cerver que los servicios ya documentaron** (en sus documentos, fuera de este repositorio):
- Uploads truncados cuando se llena el tmpfs: cerver reporta éxito y `saved_filename`. Los servicios comparan contra
  `http_multi_part_get_total_wrote`.
- Apagado: el handler de SIGTERM puede no correr mientras `cerver_start` bloquea, y `cerver_shutdown` no espera a los
  handlers en curso.
- Agotamiento del pool por handlers síncronos de 15–25 s.
- La trampa del orden de rutas: `:id/{literal}` hace match con cualquier primer segmento.
- Multipart:
  - `content_type` siempre es None;
  - `mpart_has_field` reinicia el iterador;
  - los validadores `validate_mparts_*` y `validate_query_*` caen al default en silencio y no reciben `errors`.

## 3. Estado actual (rama `http`)

**2026-11-19: la Beta 2.0b-78.** Los archivos del core son los de la 1.9.1 de `core` tal cual, con sus `@since`
(las lecturas directas del cliente que liberaban su conexión, la vigilancia de `free ()` de `test/faults/`): el diff
del core entre las dos ramas solo deja lo web y `version.h`, la condición de la 2.0. Del lado de HTTP lleva los
arreglos que la 3.0 encontró y que también aplicaban aquí:
- los contadores de las peticiones limitadas y vencidas, atómicos;
- las stats de los archivos de multipart, solo con los archivos;
- el uptime de la info y de las métricas, calculado por respuesta;
- las cabeceras por default y el CORS de cada cerver, no los del primero del proceso.

También lleva los tests que faltaban (el fin de una conexión al agotar su send timeout y un par con su cerver
ocioso).

**2026-11-16: la Beta 2.0b-77.** Las fases 0–3b están hechas; la Fase 4 es la línea 2.1 (`nightly`). De la 2.0b-62
a la 2.0b-77 la línea recibió:
- los ports del core de la 1.8 y de la 1.9: el protocolo portable, UDP, IPv6, los pools, la estructura de la 3.0 con
  Doxygen y Apache-2.0, la auditoría con los analizadores, `thpool_has_queued ()` y el waiter del thpool;
- la desconexión del cliente HTTP (2.0b-65);
- la seguridad de JWT y JSON (2.0b-67);
- los objetos calientes reciclados (2.0b-68: GET 0 y POST JSON 14 asignaciones por petición);
- los arreglos de la auditoría (2.0b-71, 2.0b-72);
- un envío que agota su timeout, que termina su conexión (2.0b-77).

El detalle de cada beta, en su `CHANGELOG.md` y en `incompatibilities.md`.

**Lo que queda para la 2.0:**
- las betas estables en producción;
- la integración de la 2.1 después de la 2.0.

Lo de abajo es el estado como se escribió en cada fase.

**2026-11-06: la Fase 3 y la suite de tests se publicaron en la Beta 2.0b-59**, con la migración de cuatro de los
servicios que usan cerver validada en test (§4.3.4). La Beta 2.0b-60 publicó la Fase 3b (§4.3.5), sin WebSocket, y los
arreglos de CI de 2.0b-59 (el crecimiento geométrico de `String` y la reserva del body).

**2026-11-08: la Beta 2.0b-61** (§4.3.6) trae los tres arreglos que no necesitan el event loop: el 500 de un handler
sin respuesta, la espera con `poll` en un socket no bloqueante lleno y la secuencia de los uploads; además, `gcc:16.2`
en los Dockerfiles. La Fase 4 pasó a ser la línea 2.1 (`nightly`), que nace de `http` después de esta beta. El
detalle está en el documento de contexto del módulo http, fuera de este repositorio.

- **Rutas:**
  - árbol radix (`http/tree.c`) compilado en `cerver_start`, con prioridad estático > parámetro > comodín;
  - grupos con herencia y endpoints por `(ruta, método)`, params por nombre y validadores;
  - middlewares `before` / `after`;
  - la API vieja (`http_route_*`) se traduce al árbol (`http/compatibility.c`).
- **Semántica:**
  - `PATCH`, HEAD desde GET, OPTIONS automático, 405 opt-in;
  - política del `/` final;
  - `max_body` por endpoint.
- **Rendimiento:**
  - match sin asignaciones (~40 ns contra ~180–230 ns con las rutas reales de dos servicios de producción);
  - lookup de cabeceras por hash;
  - cabeceras custom en la arena;
  - respuestas con un solo `sendmsg`.

**La Fase 2** (sobre la Beta 2.0b-57) quedó así:

- **thpool:**
  - una cola acotada (ring buffer) con las políticas `wait` / `reject`;
  - hilos joinables y drenado con deadline;
  - TSan limpio en todos los unit tests.
- **Accept:**
  - sin hilos desprendidos;
  - EINTR = stop ordenado;
  - fd de reserva para `EMFILE`;
  - backlog `SOMAXCONN`;
  - `SO_REUSEPORT` aparte.
- **Apagado:**
  - `cerver_teardown` drena antes de liberar;
  - los hilos de cerver bloquean SIGINT / SIGTERM.
- **Deadlines:** de cabeceras (408), total opcional y `SO_SNDTIMEO`.
- **Memoria:**
  - arenas por hilo para el request;
  - `Socket` con contador de referencias, sin pool.
- **Collections:** los bugs de dlist, AVL, htab y pool corregidos.
- **TCP:** el ensamblado de paquetes se reescribió en `receive.c` (cerver y cliente), y `test/handler` recibe 100 de
  100.

Lo que queda para las fases siguientes:

- la respuesta diferida desde otro hilo (la conexión se cierra cuando el handler termina);
- las listas intrusivas;
- la conexión web sin `ConnectionStats` / `PacketsPerType`, la mayor parte de las 8 asignaciones restantes por GET
  (eran 11 antes de 2.0b-60; POST JSON pasó de 35 a 28).

El estado previo a las Fases 0 y 1:

| Cambio | Archivos | Estado |
|---|---|---|
| **`Connection: close` en todas las respuestas.** cerver cierra después de cada petición, pero respondía `HTTP/1.1` sin decirlo; nginx reutilizaba la conexión y recibía RST → 502 | `include/cerver/http/response.h` (`HTTP_RESPONSE_CONNECTION_CLOSE_HEADER`), los 7 constructores de cabeceras en `http/response.c`, `test/http/responses.c` | arreglo definitivo hasta la Fase 4 |
| **Lock de `pool_push`.** `dlist_end ()` se leía fuera del mutex que protege la inserción | `collections/pool.c:99-115` | arreglo definitivo |
| Instrumentación `CERVER_DIAGNOSTICS` | `cerver.c`, `connection.c`, `handler.c`, `http/http.c`, `http/response.c` | provisional: se integra en la Fase 0 |

Validado en test con la imagen devel de un servicio de producción: el reproductor pasó de 2–3 % de 502 a 0 de 640, y `peak` de 0.90 % de
errores a 0 de 12,610.

---

## 4. Fases

Cada fase cierra con:
1. compilación con `TYPE=development|test|beta|production` y `CC=g++`, sin warnings nuevos;
2. `bash test/run.sh` en verde (y desde la Fase 0, con sanitizers);
3. los bindings de pycerver al día (§4.6);
4. la validación devel en test (§6);
5. el commit dedicado de versión ("Updated version to Beta 2.0b-N") con su `CHANGELOG.md`;
6. un documento de contexto, fuera de este repositorio.

### 4.0 Fase 0 — Integración y base de pruebas

**Objetivo:** dejar los arreglos actuales integrados con las convenciones del repo, tener tests confiables y la
cadena devel lista para validar las fases siguientes.

**0.1 Integrar la instrumentación.** Desaparece `CERVER_DIAGNOSTICS`. Cada log pasa al define de su módulo, y los
errores reales se loguean siempre. Se quita el prefijo `[DIAGNOSTICS]` y se usa el formato existente,
`función () - detalle`.

| Archivo | Bloque actual | Destino |
|---|---|---|
| `cerver.c` (`cerver_sockets_pool_push` / `_pop`) | detectores `socket still open`, `socket in use`, `pool corrupted` | `#ifdef SOCKET_DEBUG`, con chequeo de NULL de `cerver->sockets_pool` (hoy se desreferencia sin verificar) |
| `connection.c` (`connection_end`) | log `close fd N - ip:puerto` | `#ifdef CONNECTION_DEBUG` |
| `connection.c` (`connection_end`) | `close () failed` | siempre (`LOG_TYPE_WARNING`, `LOG_TYPE_CONNECTION`) |
| `handler.c` (`cerver_receive_http_actual`) | `recv () failed` con errno y `strerror_r` | siempre (warning) |
| `handler.c` | struct `HttpReceiveDiagnostics` (`last_rc`, `last_errno`, `n_recvs`) | se conserva sin `#ifdef`: cuesta tres asignaciones por `recv` y alimenta el log de `Bad request` |
| `handler.c` (`cerver_receive_http`, inicio del worker) | chequeo con `getpeername` del fd y del puerto | `#ifdef HANDLER_DEBUG` (es una syscall por petición) |
| `handler.c` (`cerver_register_new_connection`) | `accepted fd N - ip:puerto` | `#ifdef HANDLER_DEBUG` |
| `handler.c` (el `default:` de `Bad request`) | log extendido (status, recibido, `recv`s, rc, errno, parser, running, tiempo) | siempre: reemplaza al `"%s -> Bad request"` plano |
| `http/http.c` (`http_receive_handle`) | `parser error` | siempre, fusionado con el `cerver_log_error` existente en una línea (n parsed, received, `http_errno_name`, descripción, status) |
| `http/response.c` (`http_response_send_actual`) | `send () failed` | siempre (warning, con errno y bytes pendientes) |

Además, el `Dockerfile.devel` de la imagen de los servicios pasa su `CERVER_DEFINES` por omisión a `-D _GNU_SOURCE`.

**0.2 Tests.**
- **El test del arreglo de `pool_push`:** un `test/collections/pool.c` nuevo con N hilos haciendo `pool_push` /
  `pool_pop` concurrentes. Al final se verifican `size`, `start` y `end`. Se registra en `test/collections/collections.c`
  y `collections.h`.
- **Arreglar los dos binarios que fallan con gcc 13.** También fallan en el tag `2.0b-56` intacto, y son bugs de los
  tests, no del código:
  - `test/collections/htab.c:277-280` reinserta `data`, que aún apunta al elemento idx 9 liberado en la línea 252, y
    `htab_destroy` lo libera de nuevo. glibc ≥ 2.29 aborta por el double free.
  - `test/utils/c_strings.c:28-30` escribe 41 bytes en un buffer de 32 a propósito ("this causes an overflow"):
    `-fstack-protector` aborta.
  - `test/utils/math.c:62`: `random_int_in_range` es inclusivo, pero el test verifica el rango estricto, así que
    falla de vez en cuando.
- Agregar `./test/bin/version` a `test/run.sh`.

**0.3 Herramientas.**
- `make SANITIZER=address|thread|undefined`, que agrega `-fsanitize=… -fno-omit-frame-pointer` a la librería, los tests
  y los ejemplos.
- `valgrind --leak-check=full --error-exitcode=1` sobre los unit tests.
- CI: los workflows usan `actions/*@v2` y `upload-artifact@v2`, que GitHub deshabilitó. Pasar a `@v4`, agregar una
  matriz de sanitizers y correr `test/handler` (`testhandler`), que hoy no corre.
- `build.yml` corre `make test` en modo development; agregar `TYPE=test`.

**0.4 pycerver y la cadena devel.**
- El `Dockerfile.devel` de la imagen de los servicios: `pip install` desde un `--build-context pycerver` con la copia
  local de pycerver en lugar de `pycerver==0.9.8`. `devel.sh` agrega `PYCERVER_DIR`.
- **Auditoría de bindings.** Hay unas 50 funciones `http_*` exportadas sin binding, por ejemplo:
  - `http_cerver_auth_generate_jwt`, `_validate_jwt`, `_load_key`;
  - `http_response_add_custom_header`;
  - `http_request_get_bytes_range`, `http_request_multi_parts_get_all_saved_filenames`;
  - `http_url_decode` / `_encode`, `http_receive_status_str`, `http_request_content_type_is_json`.

  Para obtener la lista se comparan los `CERVER_EXPORT` / `CERVER_PUBLIC` de `include/cerver/**` contra los
  `lib.<símbolo>` de `py-cerver/cerver/**`.
  - Hay que agregar los que son API de usuario, con `argtypes` y `restype` verificados contra el header.
  - Corregir los tipos que no coinciden: `Cerver.receive_buffer_size` es `u32` (`include/cerver/cerver.h:312`), pero
    `cerver_set_receive_buffer_size` recibe `size_t`.
  - Si falta un símbolo, ctypes falla al importar. Por eso se verifica con `python -c "import cerver, cerver.http"`
    dentro de la imagen.
- Nuevos `Dockerfile.devel` y `devel.sh` del servicio de encuestas, con el patrón del servicio de fotos, y su override
  de compose en test.

**Criterio de salida:**
- `test/run.sh` en verde con gcc 13 y con ASan;
- las tres imágenes devel construidas;
- el servicio de fotos validado de nuevo (sin regresión del 502);
- bump a **2.0b-57**.

### 4.1 Fase 1 — Correctitud HTTP: el bug del body y la seguridad

**La causa raíz del bug "del buffer".** Cada `recv ()` se pasa directo a `http_parser_execute`
(`handler.c:2273` → `http/http.c:3030`). Cuando un token cruza el límite entre dos `recv`, http_parser llama
**varias veces** a `on_url`, `on_header_field`, `on_header_value` y `on_body`, una vez por pedazo. Los callbacks de
cerver suponen que cada llamada trae el token completo:

| # | Bug | Dónde | Escenario | Efecto |
|---|---|---|---|---|
| 1 | El append del body **no escribe el NUL** | `types/string.c:246-258` (`str_append_n_from_c_string`: `strncpy` de `n` bytes sin terminador; el último byte del `realloc` queda sin inicializar), llamado desde `http/http.c:1764-1770` | un body JSON que llega en dos o más `on_body` | `request->body->str` trae basura después de los datos: `json_loads` falla o lee de más. Si el body es urlencoded, `http_url_decode` hace `strlen` fuera del buffer |
| 2 | **Un valor de cabecera partido conserva solo el último pedazo** (y el anterior se fuga) | `http/http.c:1723-1749` | un `recv` que termina dentro de `Content-Type: multipart/form-data; boundary=…` | `is_multipart` falla o el boundary queda truncado: el multipart se pierde en silencio. Un `Authorization` partido da 401 |
| 3 | **Un nombre de cabecera partido se evalúa por pedazos** | `http/http.c:1697-1720` | `"Content-Ty"` + `"pe"` | dos cabeceras custom falsas, `headers[HTTP_HEADER_CONTENT_TYPE]` en NULL. El mismo efecto que el bug 2 |
| 4 | **Una URL partida conserva solo el último pedazo** (y la anterior se fuga) | `http/http.c:1676-1693` | una URL larga o un `recv` muy corto | ruta equivocada o 404, query equivocada |
| 5 | urlencoded con la longitud **previa** a la decodificación | `http/http.c:2485-2491` | cualquier body urlencoded con `%XX` | el último valor lee más allá del NUL, aunque no haya cortes |
| 6 | El primer chunk del body se crea con `str_create ("%.*s")` | `http/http.c:1765` | un body binario que no es multipart | se trunca en el primer 0x00 |
| 7 | `query->len` cuenta el `?` | `http/http.c:1580-1586`, usado en `:2467` | cualquier query | `real_query + query->len` apunta un byte después del NUL |

**Por qué un buffer más grande "lo arregla", y por qué no hay un valor correcto.**
- Con un buffer más grande hay menos `recv`, así que se parten menos tokens. Si todo llega en un `recv`, solo corre el
  camino correcto (`str_create`).
- Pero sobre una red real `recv ()` devuelve lo que haya llegado (segmentos de ~1448 bytes), sea cual sea el buffer.
- Los clientes que escriben las cabeceras y el body por separado, los bodies chunked y las cabeceras de más de 4 KB
  (JWT y cookies grandes) parten tokens con cualquier valor.
- Por eso cada servicio "funciona" con un valor distinto: depende del tamaño típico de sus peticiones.

**Arreglos:**
- Acumular URL, nombre y valor de cabecera entre callbacks. El token se cierra cuando cambia el tipo de callback: un
  `on_header_value` cierra el nombre, y el siguiente `on_header_field` o `on_headers_complete` cierra el valor.
  - El patrón ya existe y funciona en los callbacks de multipart (`http/http.c:1941-1984`, commits `e4ec141c`,
    `b2e763ca` y `a24a7da4`).
  - Las cabeceras duplicadas se concatenan con `, ` o se rechazan, según la RFC 9110 §5.3, en lugar de fugarse.
- Body con un buffer binario de longitud explícita (sin `%.*s`) y terminador NUL siempre. Hay que corregir
  `str_append_n_from_c_string` y el test que pasa por suerte (`test/types/string.c:363`).
- Corregir la longitud de urlencoded (bug 5) y de la query (bug 7).
- **Límites configurables**, cada uno con su respuesta:

  | Límite | Respuesta |
  |---|---|
  | `max_body_size` | 413 |
  | `max_url_size` | 414 |
  | `max_header_size` | 431 |
  | `max_headers` | 431 |
  | `max_multipart_parts` | 413 |
  | `max_file_size` | 413 |

  Hoy no hay ninguno: el body crece con `realloc` sin tope, y cada cabecera custom es un `malloc` de 768 bytes
  (`include/cerver/http/custom.h:8-9`). El único límite es `HTTP_MAX_HEADER_SIZE` de 80 KB
  (`include/cerver/http/http_parser.h:50`).
- Con esos límites, `CERVER_RECEIVE_BUFFER_SIZE` queda como perilla de rendimiento. Se recomienda un valor uniforme
  (p. ej. 16384) en todos los composes.
- Responder `100 Continue` cuando llega `Expect: 100-continue`.
- **Pipelining:** si llega una segunda petición en el mismo buffer, hoy se parsea y su handler corre sobre fd -1,
  porque `on_message_complete` llama a `connection_end` (`http/http.c:3017-3019`) y http_parser sigue. Con
  `http_parser_pause` o devolviendo distinto de cero se detiene el parseo.
- `receive_status` y el log de `Bad request` deben distinguir timeout, cierre del cliente, error del parser y límite
  excedido. El struct de diagnóstico de la Fase 0 ya tiene los datos.

**Seguridad (alta prioridad):**

| Bug | Dónde | Arreglo |
|---|---|---|
| **Path traversal en estáticos.** El path se concatena sin normalizar, así que `GET /../../etc/passwd` con un socket crudo o con `curl --path-as-is` funciona. No se rechazan directorios (no hay `S_ISREG`), y `c_string_concat_safe` deja el filename anterior si el path no cabe | `http/http.c:2917-2966` (`http_receive_handle_serve_file`, con un `// TODO: handle authentication`) | `realpath` con verificación de prefijo, rechazar `..` y lo que no sea `S_ISREG`, auth en estáticos |
| **Lectura del Bearer fuera de límites.** `str + sizeof ("Bearer")` sin verificar el prefijo ni la longitud | `http/http.c:2635` | validar `"Bearer "` y la longitud |
| **Índice de tokens de ruta.** Una URL con más de 16 segmentos lee `routes_tokens[n_tokens - 1]` fuera del arreglo: un crash remoto | `http/http.c:2555` | el límite se verifica (y en la Fase 3 desaparecen las cubetas) |
| **Multipart antes del auth.** Los archivos se abren y escriben en los callbacks (`http/http.c:2091-2095`, `:2157`), antes del match de ruta y del auth, que corren en `on_message_complete`. Un cliente sin autenticar escribe en disco en cualquier ruta | `http/http.c` | resolver ruta y auth en `on_headers_complete`, antes de aceptar el body |
| Archivos de upload con `O_CREAT \| O_WRONLY`, sin `O_TRUNC` ni `O_EXCL` y con modo 0777 | `http/http.c:2093`, `include/cerver/http/http.h:27-28` | `O_EXCL` y 0644 por omisión (directorios 0755). Reintentar las escrituras cortas |
| Upload truncado reportado como éxito (el tmpfs lleno) | escritura de multipart | si falla el `write`, se marca la parte con error y el request queda en error (hoy los servicios lo detectan a mano) |
| Se ignora el retorno de `multipart_parser_execute` | `http/http.c:2213`, `:2249` | un boundary inválido se convierte en 400 |
| La búsqueda de boundary de respaldo (`http_receive_handle_mpart_body_look_for_boundary`) busca chunk por chunk (no ve un boundary partido), descarta lo anterior y lee `found + 24` más allá de `length` | `http/http.c:2219-2254` | se elimina: con el bug 2 arreglado, el boundary siempre sale de la cabecera |

**Envío:**
- `send (…, 0)` sin `MSG_NOSIGNAL` (`http/response.c:705`), y la librería no ignora `SIGPIPE`: un RST del cliente
  mata el proceso. Solo algunos servidores de test hacen `signal (SIGPIPE, SIG_IGN)`.
- Manejar `EINTR` y `EAGAIN` en `send`.
- El loop de `sendfile` (`http/response.c:842-874`) se detiene en silencio ante un error y reporta éxito.
- Cerrar con `shutdown (SHUT_WR)` y un drenado corto en lugar de un `close ()` con datos sin leer. Un `close` con
  bytes pendientes en el socket (un error del parser, una petición pipelined) manda un RST que puede destruir la
  respuesta en vuelo.

**Tests:**
- un *feeder* que pase cada petición del corpus a `http_receive_handle` partida **en cada offset de byte posible**
  (URL, nombres, valores y body), además de 1 byte por `recv`;
- pipelining, cabeceras duplicadas, Authorization corto, `..` en estáticos;
- cada límite con su código;
- multipart con el boundary partido.

**Criterio de salida:** el escenario de encuestas de §6 pasa con buffers de 1024, 4096, 8192 y 16384 bytes.

### 4.2 Fase 2 — Concurrencia incremental (sobre el modelo actual)

**Estado (2026-11-05): implementada y validada.**

- La evidencia y las decisiones están en el documento de contexto del módulo, fuera de este repositorio.
- Los puntos de esta sección describen el código **antes** de la fase.
- Desviaciones del plan:
  - `job_queue` (los Handlers) conserva su semáforo binario, porque cada cola tiene un solo consumidor;
  - las arenas cubren el request (structs, URL, query y cabeceras conocidas) pero no el body ni multipart;
  - el ensamblado TCP quedó en `receive.c`, compartido por el cerver y el cliente.

**El modelo actual.**
- Las cervers web **ignoran `handler_type`**: `cerver_register_new_connection_normal` (`handler.c:2852`) manda todo a
  `cerver_register_new_connection_normal_web` (`handler.c:2583-2655`).
- Cada conexión aceptada es un job bloqueante del thpool.
- **Si `thpool_is_full ()`, se crea un hilo desprendido nuevo** (`handler.c:2598-2615`). No hay tope, así que bajo
  carga (el proxy de inferencia con handlers de 180 s) se crean hilos sin límite, con stacks de 8 MB.
- Cada petición hace unos 15 `malloc`: Connection, ConnectionStats y sus dos `packets_per_type`, CerverReceive,
  HttpReceive, `http_parser`, HttpRequest, file stats, Job, las Strings de URL, query y cabeceras, el body y la copia
  de `http_response_compile`.

**thpool (`threads/`):**

| Bug o ineficiencia | Dónde | Arreglo |
|---|---|---|
| `thpool_is_full` compara los hilos trabajando contra los vivos y no cuenta la cola | `threads/thpool.c:318-326` | cola **acotada**, con política configurable (esperar, rechazar con 503 + `Retry-After`). Se eliminan los hilos desprendidos |
| Un `malloc` y un `free` por job, aunque la cola tiene su pool de `Job` | `threads/thpool.c:339-340`, `:177`; `threads/jobs.c:302-319` | reutilizar el pool de jobs |
| Tres locks por push o pull (el `rwmutex` de la cola, el mutex de la dlist y el bsem), y el bsem binario funde los posts | `threads/jobs.c:342-358`, `:485-510` | un solo mutex con una condvar de contador, o un ring buffer acotado |
| Espera activa sin lock al arrancar, que se cuelga para siempre si falla `pthread_create` | `threads/thpool.c:248` | condvar y verificar `pool_thread_init` |
| `calloc (n, sizeof (PoolThread))` en lugar de `sizeof (PoolThread *)` | `threads/thpool.c:210` | corregir |
| `bsem_reset` vuelve a inicializar (`malloc`) el mutex y la condvar con hilos esperando | `threads/bsem.c:66-68` | reset sin realocar |
| `pthread_attr_destroy` nunca se llama | `threads/thread.c:29`, `:56` | llamarlo |
| `keep_alive` y los contadores son `volatile`, no atómicos | `threads/thpool.c` | `__atomic` |

**Accept y poll (`handler.c`):**
- `cerver->fds[i].fd == -1;` es una comparación, no una asignación, y su warning está silenciado con un pragma
  (`handler.c:3039`). Además el `realloc` se asigna sobre el mismo puntero, y `max_n_fds` se duplica antes del chequeo
  (`handler.c:3026-3031`).
- `poll ()` corre sin `poll_lock` mientras los jobs de accept hacen `realloc` del mismo arreglo (`handler.c:3350`): un
  use-after-free.
- `poll` recorre todos los slots en cada despertar y crea un `CerverReceive` (un `malloc` más búsquedas) aunque
  `revents == 0`.
- `switch (revents)` compara valores exactos, así que `POLLIN | POLLHUP` cae en el `default` (`handler.c:3258`).
- **Un `EINTR` en `poll` o en `accept` detiene el servidor** (`handler.c:3357-3366`, `:2961-2965`).
- `EMFILE` / `ENFILE` hacen un busy-loop con `perror`: hace falta un fd de reserva y backoff. `ECONNABORTED` no se
  maneja. `new_fd > 0` trata el fd 0 como error.
- Si falla `cerver_connection_create`, el fd aceptado se fuga (`handler.c:2930`, que tiene un FIXME).
- El backlog por omisión es 10 (`include/cerver/cerver.h:32`). Usar `SOMAXCONN` o un valor configurable.
- `SO_REUSEADDR` también activa `SO_REUSEPORT` (`network.c:194`), así que dos servidores pueden hacer bind al mismo
  puerto sin error. Hay que separarlos.
- `sock_set_blocking` está invertido (`network.c:46`), y `cerver.c:1424` depende de esa inversión.

**Ciclo de vida de conexiones y sockets:**
- `connection_delete` llama a `socket_delete ()` y después usa el socket en `connection_end ()`
  (`connection.c:190-196`).
- El pool de sockets reutiliza `Socket*` (`connection.c:583-599`), lo que crea un problema ABA: un puntero viejo en
  otro hilo actúa sobre el fd de una conexión nueva. El pool nunca se encoge y cada Socket carga dos mutex del heap.
- **La conexión se cierra al terminar el handler, no al responder** (`http/http.c:3017-3019`). Un handler que difiere
  su respuesta a otro hilo escribe sobre fd -1 o sobre un fd reutilizado. Se necesita un ciclo de vida explícito: el
  handler termina, la respuesta se envía, y entonces se cierra.
- `cerver_inactive_check` es recursivo y no verifica NULL (`cerver.c:2107`): segfault en cuanto se activa
  `inactive_clients`. Además recorre el AVL sin lock.
- `cerver_update` calcula el tiempo de frame solo con diferencias de `tv_nsec`, lo que falla al cruzar cada segundo
  (`cerver.c:2466`, `:2476`).
- Las carreras de tipo `dlist_end` que quedan: `queue_push` (`collections/queue.c:82`), `dlist_insert_at`
  (`collections/dlist.c:605`), `client_connection_add` (`client.c:588`) y `connection_register_to_client`
  (`connection.c:688`).
- `connect ()` con `sizeof (struct sockaddr)` rompe IPv6 (`connection.c:533-535`).

**Apagado:**
- `cerver_shutdown` solo hace `close (listen_fd)` (`cerver.c:2559-2588`). En Linux eso no despierta a un hilo
  bloqueado en `accept`; se necesita `shutdown ()` o un fd de despertar.
- `cerver_clean` libera las rutas del HTTP cerver (`cerver.c:2664`) y los clientes (`:2684`) **antes** de destruir el
  thpool (`:2726`). Los workers que siguen corriendo usan memoria liberada.
- `thpool_destroy` (`threads/thpool.c:370-396`) libera los jobs en cola sin correrlos: fuga sus `CerverReceive` y
  nunca cierra sus fds.
- **Drenado con deadline:** dejar de aceptar, terminar las peticiones en curso hasta N segundos y después cerrar. Es lo
  que necesita el rolling deploy del backend.

**Estado compartido y timeouts:**
- `isRunning` (`include/cerver/cerver.h:244`) y las estadísticas de `cerver->stats` (`handler.c:2268-2269`,
  `http/response.c:744`, `:866`) se actualizan desde muchos hilos sin atómicos: pasar a `__atomic`.
- `SO_RCVTIMEO` de 5 s es **por `recv`, no por petición** (`include/cerver/handler.h:195`): un cliente slowloris que
  manda un byte cada 4 s ocupa un worker para siempre. Se necesita un deadline por petición (cabeceras y body).
- No hay `SO_SNDTIMEO`, así que un lector lento bloquea un worker en `send` sin límite.

**Collections (`collections/`):**

| Estructura | Bug | Dónde |
|---|---|---|
| dlist | `insert_after` en medio de la lista nunca asigna `element->next->prev = le`: corrompe los enlaces hacia atrás | `collections/dlist.c:92-96` |
| dlist | `insert_in_order` solo maneja resultados -1, 0 y 1 del comparador (con `strcmp` no inserta nada) | `collections/dlist.c:704` |
| dlist | `dlist_get_element` ignora su `compare` y usa `dlist->compare` (crash si es NULL) | `collections/dlist.c:1048` |
| dlist | `sort` no actualiza `end`, `merge_two` no asigna `prev` y `split_half` no asigna `end` | `collections/dlist.c:1175`, `:254`, `:1295` |
| dlist | `remove_at` y `get_at` leen `size` fuera del lock; `search`, `get_element` y `copy` no hacen lock | `collections/dlist.c:902`, `:1062`, `:1082` |
| AVL | la doble rotación llama a `avl_balance_fix` con el nodo equivocado (NULL en el caso simple 3, 1, 2): segfault | `collections/avl.c:380`, `:415` |
| AVL | el borrado de un nodo con dos hijos no rebalancea: los factores derivan y rotaciones posteriores desreferencian NULL | `collections/avl.c:591` |
| htab | el hash es la suma de bytes módulo el tamaño, y la tabla nunca crece (128 para el mapa de clientes, `cerver.c:1555`) | `collections/htab.c:14-24` |
| htab | `calloc` con `sizeof (HtabBucket)` en lugar del puntero; el mutex solo se crea si `size > 0` | `collections/htab.c:241`, `:252` |
| htab | los lookups se detienen en cualquier nodo con `val == NULL`; un insert duplicado falla en silencio | `collections/htab.c:326`, `:432` |
| pool | `pool_create` nunca asigna `create` | `collections/pool.c` |

La dirección general es dejar de pagar un `malloc` por nodo y un mutex del heap por colección en el camino caliente:
listas intrusivas, arenas por petición y locks solo donde de verdad se comparte.

**Tests:**
- invariantes de dlist después de cada operación (recorrido hacia adelante y hacia atrás, `size`, `start`, `end`);
- AVL aleatorio con verificador de balance;
- colisiones de htab y reutilización de fd;
- `pool` y `queue` con 8 hilos × 1 M operaciones;
- ráfaga de thpool mucho mayor que el número de hilos, y destroy con la cola llena;
- TSan en todo lo anterior;
- el escenario de saturación del proxy de inferencia (§6).

**Criterio de salida:**
- TSan limpio en los unit tests;
- el proxy de inferencia saturado responde 503 en lugar de crear hilos;
- `docker stop` drena sin cortar peticiones.

### 4.3 Fase 3 — Capacidades HTTP, con el registro de rutas como eje

**Estado (2026-11-05): implementada** en cerver, pycerver y las librerías de los servicios, y **migrados** cuatro de
los servicios que usan cerver (§4.3.4). Uno ya corre en test con la imagen devel; falta validar en test los otros tres.

**Alcance real:** el router y su semántica, más las cabeceras zero-copy y el envío con un solo `sendmsg`. Chunked,
Date / ETag / 304, request id, métricas y WebSocket pasan a la Fase 3b (§4.3.5).

**Decisiones de la planeación:**

| Tema | Decisión |
|---|---|
| Compatibilidad | La API vieja se conserva en `http/compatibility.c`, obsoleta. Se quita en la 3.0 (§4.4) |
| Prioridad | Estático > parámetro > comodín para todos, compat incluida. Las 11 rutas tapadas de los servicios empiezan a responder |
| Errores de registro | Fatales en la API nueva (`cerver_start` falla); warning en compat (gana la primera) |
| Nombres de parámetro | Viven en el endpoint, así que una posición puede tener varios nombres |
| `/` final | Tolerante por default; `strict` y `redirect` (308) configurables; `//` responde 404 |
| 405 | Opt-in, con un handler configurable y `http_receive_get_allow ()` |
| OPTIONS / CORS | OPTIONS automático (204 + `Allow`); el preflight CORS por grupo / endpoint es opt-in |
| Validadores | `objectid`, `int`, `uuid` y custom; un valor rechazado no hace match (404) |
| Middlewares | `before` / `after` en C y en Python, por cerver, grupo y endpoint |
| Python | Grupos + funciones y decoradores encima, en pycerver y en la librería de los servicios |
| Archivos | Una palabra por archivo: `tree.c`, `middleware.c`, `validator.c`, `compatibility.c` |

**El diagnóstico de abajo corregido con el código de la Fase 2:**
- los desbordes de más de 16 segmentos y de más de 8 parámetros ya estaban protegidos;
- el servicio de fotos registra 256 rutas (las ~500 son de otro servicio, en 11 top-level);
- `http_route_set_handler` sí se usa (8 llamadas en 6 servicios);
- las citas de línea se movieron.

#### 4.3.1 Rutas: el diagnóstico

Fuentes: `http/route.c`, `include/cerver/http/route.h`, y `http_receive_handle_select` /
`http_receive_handle_select_children` / `http_receive_handle_match` en `http/http.c:2460-2820`.

**Estructura y registro:**
- **Un solo nivel de anidación.** `http_route_init` (`http/route.c:434-499`) solo prepara a los hijos directos de cada
  ruta top-level. Un nieto (`http_route_child_add` sobre un hijo) calcula su `route->route` pero nunca se indexa.
- **Las rutas top-level no aceptan parámetros.** Se comparan con `strcmp` exacto (`http/http.c:2757`), así que
  `/users/:id` como top-level nunca hace match.
- **Se indexan por número de tokens en 16 cubetas fijas** (`DEFAULT_ROUTES_TOKENS_SIZE`,
  `include/cerver/http/route.h:15`):
  - una URL con más de 16 segmentos lee fuera de límites (`http/http.c:2555`);
  - una ruta hija con más de 16 tokens escribe fuera de límites en `http_route_init`;
  - el `calloc` de `routes` usa `sizeof (HttpRoute)` en lugar de `sizeof (HttpRoute *)` (`http/route.c:474`).
- **El auth, el modifier y el custom data son de la ruta, no del método.** Para tener el mismo path con métodos de
  distinta configuración hay que crear dos rutas, y entonces la primera registrada tapa a la segunda. Ningún servicio
  usa `http_route_set_handler`.
  - Esto **no** es una crítica a los paths de la API: endpoints como `POST /items/:id/delete` son diseño de la API y se
    respetan. El router nuevo debe soportar cualquier estilo de path.
- **Sin validaciones al registrar:** no se detectan duplicados ni conflictos de parámetros, no se valida el formato
  (`//`, `/` final, `:` vacío) ni hay verificación al hacer `cerver_start`. Tampoco hay un error de registro que el
  usuario pueda ver.
- **Parámetros sin nombre.** `:id` se reemplaza por `*` (`http/route.c:460-467`). El handler los obtiene solo por
  índice (`http_request_get_param_at_idx`) y sin percent-decode. `REQUEST_PARAMS_SIZE` es 8
  (`include/cerver/http/request.h:49`) y los parámetros se escriben sin chequeo de límite (`http/http.c:2587`): una
  ruta con más de 8 parámetros desborda.

**El match en cada petición:**
- **Es lineal.** Recorre las rutas top-level y, dentro de la cubeta de tokens, todos los hijos con un `strcmp` por
  token.
  - un servicio de producción registra unas 500 rutas bajo una sola top-level.
  - Cada petición hace además `c_string_split` (`utils/utils.c:324`), con un `strdup` y un `malloc` por segmento.
- **El prefijo se busca con `strstr` en cualquier posición** (`http/http.c:2539`) y luego se recorta por longitud,
  como si estuviera al inicio:
  - `/x/api/…` hace match con `/api`;
  - `/apiv2/users` hace match con `/api`, porque no se verifica el límite de segmento.
- **Gana la primera ruta registrada.** Un `*` acepta cualquier segmento y no hay prioridad de estático sobre parámetro.
  Es la trampa del orden que los servicios ya documentaron.
- **`/` final y segmentos vacíos.** `c_string_split` colapsa `//` y descarta el `/` final, así que `/api/` no hace
  match y `/api//users` hace match con `/api/users`.
- **Métodos:**
  - `PATCH` (28 en http_parser) es mayor o igual a `HTTP_HANDLERS_COUNT` (8, `include/cerver/http/route.h:77`) y cae en
    catch-all;
  - una ruta que existe pero no tiene handler para el método cae en catch-all (200 o 404) en lugar de **405 con
    `Allow`**;
  - `HEAD` no usa el handler de `GET`;
  - no hay `OPTIONS` automático ni preflight CORS por ruta.
- Cada 404 escribe un warning (`http/http.c:2427-2431`).
- Las estadísticas por ruta toman un mutex en cada actualización (`http/route.c`, `http_route_stats_update`).

#### 4.3.2 Rutas: el diseño propuesto

**Árbol radix de segmentos, compilado en `cerver_start`:**
- cada nodo tiene hijos estáticos (un arreglo ordenado o un hash por segmento), un hijo de parámetro (`:name`) y un
  comodín final (`*path`);
- prioridad fija **estático > parámetro > comodín**, sin importar el orden de registro;
- anidación sin límite y parámetros en cualquier nivel, también en top-level.

**Match sin asignaciones:**
- se recorre la URL en su mismo buffer, segmento por segmento, como `(ptr, len)`;
- los parámetros quedan como slices en un arreglo del request, con tamaño configurable y límite verificado;
- el percent-decode es perezoso;
- el límite de segmento se verifica siempre.

**Handlers y configuración por `(ruta, método)`:**
- cada método tiene su auth type, su authentication handler, su custom data y su modifier;
- **herencia de grupos:** un grupo define el prefijo, el auth y el custom data por omisión, y sus hijos los
  sobrescriben.

**API de registro**, en el estilo `http_route_*` del repo:
- `http_route_create (path)` + `http_route_set_method_handler (route, method, handler)`, o atajos por método;
- `http_route_group_create (prefix)` para grupos;
- el registro devuelve error ante un duplicado, un conflicto o un path inválido, con un mensaje claro;
- `http_cerver_routes_print` muestra el árbol compilado.

**Parámetros por nombre:**
- `http_request_get_param (request, "id")`, además del índice;
- validadores de tipo opcionales en la ruta (`:id<objectid>`, `:n<int>`), útiles para los ObjectId de los servicios, que
  responden 404 o 400 sin llegar al handler.

**Semántica HTTP:**
- `PATCH` y los demás métodos de http_parser (se extiende el X-macro `REQUEST_METHOD_MAP`,
  `include/cerver/http/request.h:26`);
- 405 con `Allow`;
- `HEAD` desde `GET` sin body;
- `OPTIONS` automático y preflight CORS por ruta o grupo, con la whitelist de orígenes existente;
- política configurable para el `/` final (estricta o redirección 308).

**El resto:**
- **Middlewares por ruta o grupo**, antes y después del handler: auth, request id, métricas, `max_body` por ruta
  (además del global de la Fase 1). Reemplazan el `switch` fijo de auth en `http_receive_handle_select`.
- **Estadísticas por ruta y método** con contadores atómicos.
- **Capa de compatibilidad.** `http_route_create` + `http_route_child_add` (con `:id`) se traducen al árbol nuevo y se
  marcan como obsoletas. Los servicios migran a su ritmo, y la capa se quita en la versión mayor.
  - pycerver expone la API nueva;
  - la librería de los servicios (sus funciones `*_route_create`) puede registrar auth y custom data por método;
  - **los paths de la API no se migran.**

**Tests:**
- de match, con tabla:
  - estático contra parámetro;
  - orden de registro indiferente;
  - `/` final y `//`;
  - más de 16 segmentos y más de 8 parámetros;
  - prefijo sin límite de segmento;
  - 405, `HEAD`, `OPTIONS`, `PATCH`;
  - grupos y herencia;
  - errores de registro;
- fuzzing de paths;
- **benchmark de match con las ~500 rutas reales de un servicio de producción**, el algoritmo actual contra el árbol.

#### 4.3.3 El resto de las capacidades HTTP

Lo que entró en la Fase 3:
- **Cabeceras:**
  - lookup por hash en lugar de los 56 `strcasecmp`;
  - las cabeceras custom viven en la arena, sin un `malloc` de 776 B cada una;
  - las conocidas ya estaban en la arena desde la Fase 2, una copia por cabecera, porque el buffer de `recv` se
    reutiliza.
- **Respuestas sin copias:** un solo `sendmsg` con la cabecera y el body (un `writev` con `MSG_NOSIGNAL`), en lugar de
  `malloc` + `memcpy`. Las respuestas ya compiladas se envían de su buffer.

#### 4.3.4 La migración de cuatro servicios (hecha, 2026-11-05)

- El registro de sus rutas pasó a grupos con la librería de los servicios. Los handlers, los paths y las respuestas no
  cambiaron; los parámetros se siguen leyendo por índice y las rutas no usan validadores.
- **La raíz de un grupo se registra al crearlo**, con su método y su handler, sobre `http_group_root_add (group,
  method, handler)` en C y `HttpGroup.create / subgroup / root` en pycerver. Nunca una ruta `""`.
- **Admin en grupos**: un cerver sin rutas de la API vieja cuelga `cerver/info`, `cerver/stats`,
  `cerver/stats/filesystems` y `cerver/stats/workers` del primer grupo top-level (`http_cerver_admin_group_init`),
  con el auth de admin y no el del grupo; `http_cerver_init_admin_routes` es idempotente (`admin_routes_ready`) y
  `http_cerver_routes_compile` también la llama.
- **El dump del árbol**: `http_cerver_routes_generate_json` / `http_cerver_routes_json_delete` (pycerver:
  `http_cerver_routes_json`), más los bindings de `http_route_auth_type_to_string` y `http_route_modifier_to_string`.
- **La equivalencia la prueba cada servicio**: `tests/routes_expected.py` (método, path, handler, auth/acción,
  multipart) se generó del registro viejo y se cruzó con el árbol que compiló la compat; `tests/unit/test_api_routes.py`
  lo compara contra el árbol real. Verificado con tres mutaciones (un path, un `public`, un duplicado).
- Las dos rutas duplicadas de un servicio pasaron a `:id/status/update/internal` y
  `dynamic/:id/status/update/internal`, como decían sus comentarios.
- Las suites se construyen con la imagen devel de los servicios hasta publicar su librería y reconstruir su imagen.
- Los otros 41 servicios corren con la capa de compatibilidad.
- El contexto completo está en la historia del módulo http, fuera de este repositorio.

#### 4.3.5 Fase 3b — Capacidades HTTP restantes (Beta 2.0b-60)

El uso principal de cerver es detrás de nginx: cada capacidad se prueba standalone y detrás de nginx (la versión de
producción, 1.31.6, y la stable), con el upstream en `keepalive`.

- **Cabeceras por petición.** Todas las respuestas salen por un solo `sendmsg` de cuatro partes: la cabecera compilada
  sin su `\r\n` final, las cabeceras de la petición, `\r\n` y el body. Así una respuesta compilada una vez (las de los
  servicios, las de error de cerver) recibe `Date`, `X-Request-Id`, CORS, `ETag` o `Content-Encoding` sin
  recompilarse y sin asignaciones. Una cabecera que la respuesta o el cerver ya tienen no se repite.
- **`Date`** siempre (RFC 9110 §6.6.1), cacheada por hilo y por segundo; `http_cerver_set_date_header` la apaga.
- **Chunked de entrada.** http_parser ya decodifica los chunks y rechaza `Transfer-Encoding` + `Content-Length`; los
  trailers se ignoran. Se prueba partido en cada byte, con multipart y con `Expect: 100-continue`.
- **Streaming:** `http_response_stream_begin / write / end` (chunked en HTTP/1.1, delimitado por el cierre en 1.0;
  HEAD sin body). Si el handler no lo termina, cerver lo termina.
- **ETag y 304:** los estáticos con ETag débil (tamaño y mtime) y `Last-Modified`; los handlers con el setting
  heredable `etag` (FNV-1a del body). `If-None-Match` manda sobre `If-Modified-Since`.
- **Compresión gzip** opcional (`ZLIB=1` en el makefile), con el setting heredable `compression`, un tamaño mínimo y
  los tipos comprimibles. Sin zlib la API existe y no comprime.
- **Request id** opt-in por cerver: el `X-Request-Id` entrante si es válido o un UUID v4; en la respuesta, en el log y
  con `http_request_get_id`.
- **Métricas Prometheus** en `[top level]/cerver/metrics` con el auth de admin: los stats actuales, las respuestas por
  código y un histograma de latencia por endpoint.
- **CORS automático:** los endpoints con `cors` agregan `Access-Control-Allow-Origin` y `Vary: Origin` a todas sus
  respuestas.
- **La IP real del cliente** detrás de proxies: `X-Forwarded-For` (de derecha a izquierda) o `X-Real-IP`, solo desde
  un proxy de confianza (`NONE` por default, una lista CIDR, las redes privadas o todos). En el log, con
  `http_request_get_client_ip`, y la librería de auth de los servicios la reenvía a su servicio de auth.
- **`Connection: close` se mantiene** hasta el keep-alive de la Fase 4.

#### 4.3.6 Los arreglos sin el event loop (Beta 2.0b-61)

Llegan a `nightly` por la rama. Cada uno tiene su test, que se vio fallar contra la 2.0b-60.

- **El 500 de un handler sin respuesta.**
  - Antes, un handler que regresaba sin responder dejaba la conexión cerrada sin respuesta, y nginx contestaba 502.
    Pasaba, por ejemplo, con una excepción de Python en pycerver.
  - Ahora `HttpReceive.responded` se marca en `http_response_send_vector`, por donde pasa todo envío, al intentarlo:
    un cliente que ya se fue no recibe un segundo intento.
  - Después del dispatch, una petición sin respuesta recibe `server_error` con `Connection: close` y un warning con
    el método y el path.
  - Se cuenta en `n_unanswered_requests` y en la métrica `cerver_http_requests_unanswered_total`.
- **`poll (POLLOUT)` en `EAGAIN`.**
  - Un socket no bloqueante con el buffer lleno ya no se reintenta 16 veces en caliente, que truncaba la respuesta.
    Ahora espera con `poll` lo que queda de un plazo por envío igual al `send_timeout` del cerver, o
    `CERVER_DEFAULT_SEND_TIMEOUT` si es 0.
  - `HTTP_RESPONSE_SEND_RETRIES` se quitó.
  - Un socket bloqueante sigue igual: `SO_SNDTIMEO`.
  - Los archivos y el video comparten el mismo envío con `sendfile`. El video antes ignoraba `EINTR`, `EAGAIN` y los
    errores.
  - De paso, `fd > -1` al abrir archivos y videos, porque un fd 0 es válido.
- **La secuencia de los uploads.**
  - Los generadores default usaban `fd-time`. Dos peticiones con el mismo fd (reusado al cerrar la conexión) en el
    mismo segundo compartían el directorio y mezclaban sus archivos; los nombres repetidos se numeraban.
  - Ahora cada petición toma un número atómico del `HttpCerver` la primera vez que un generador lo pide: archivo
    `%d-%ld-%zu-%u-%s` (fd-time-secuencia-índice-nombre) y directorio `%d-%ld-%zu`.
  - Las firmas no cambian.
- **`gcc:16.2` / `debian:trixie-slim`** en los Dockerfiles, como `core`. Los warnings nuevos de gcc 16 se arreglaron
  como en `core`:
  - `file_read_internal` leía cada pedazo al inicio del buffer;
  - sobraba el contador de fps del update del admin.

  Los workflows no cambian.

#### 4.3.7 El port del core de la 1.8 (Beta 2.0b-63)

El core de `core` (de la 1.8b-1 a la 1.8b-3) entra a `http`. Los archivos sin HTTP se toman de `core` y en `handler.c`,
`handler.h`, `cerver.c` y `cerver.h` se conservan las partes web (el receive HTTP, el contexto por hilo, el 503, el
registro de las conexiones web y `cerver_create_web`).

- **La funcionalidad de la 1.x:** el balancer (`CERVER_TYPE_BALANCER`), connect async, estados de la conexión, cola de
  envío y la reconexión real del cliente.
- **Asignaciones:** `Connection`, `Socket`, `CerverReceive` y `Client` reciclados en free-lists acotadas, con sus
  stats y sus valores de sincronización dentro. GET de 8 a **2** asignaciones y POST JSON de 28 a **20**
  (`test/performance.sh`), con el mismo throughput.
- **Envío:** `http/response.c` usa `socket_send_vector ()` y `socket_send_can_retry ()` del core, sus helpers locales
  se quitaron.
- **Métricas:** los contadores y los histogramas del thpool (`ThpoolStats`) en `/cerver/metrics`.
- **IPv6:** `cerver_set_bind_address`, `cerver_set_ipv6_only`, las IPv4 mapeadas como IPv4 en las conexiones y en
  `http/proxy.c` (`NETWORK_IPV4_MAPPED_OFFSET`).
- **Teardown:** handlers joinables, eventos y conexiones detachable contados en grupos, backoff interrumpible y la
  gracia del drenado.
- **Bugs del core que también estaban aquí:** el orden de `CERVER_EVENT_CLIENT_CONNECTED` (el data race del TSan del
  push de la 2.0b-62), los paquetes sin handler que se fugaban, el `FileHeader` sin NUL o con `../`, el info del cerver
  sin NUL, el `total_sent` de los envíos, `file_send_actual` con un solo `sendfile`, y los de la lista de
  `branches.md` §5.
- **Tests:** los del core (`routing`, `socket`, `network`, `client/{features,files}`, `cerver/lobby`, los pares
  `cerver/queue` y `balancer/*`, los fuzzers `receive`, `packet`, `client` y `file`), y las métricas del thpool en
  `test/http/features.c`.
- **Workflows:** los de `nightly` (`container: gcc:16.2`, `scheduled.yml`, nombres de release e imagen por rama), con
  `--sysctl net.ipv6.conf.all.disable_ipv6=0` en los contenedores de tests.

#### 4.3.8 El port de la 1.8b-4 y la 1.8b-5 (Beta 2.0b-64) — aprobado e implementado, sin commits

**El estado (2026-11-09):**

- **Sembrados desde `core`:** 63 archivos más el corpus `datagram`.
- **Mezclados a mano:** `cerver.{h,c}` y `handler.{h,c}`. Contra `core` solo les queda el bloque web.
- **En http:**
  - los pares `web/*` y nginx corren en las dos familias (`test/address.h`, `web_test_address ()` en
    `test/client/web/curl.c`, nginx con `listen [::]:80` y el cerver en `::`);
  - `proxy.c` ignora la zona al comparar con las redes de confianza;
  - `HTTP_CLIENT_IP_SIZE` y `HTTP_REQUEST_CLIENT_IP_SIZE` pasan a `NETWORK_ADDRESS_STRING_SIZE`.
- **Lo que no cambió:** el admin de workers y los pools de response, multipart y JWT no necesitaron cambios.
- **Medido con `test/performance.sh`:** GET pasa de 2 a **1** asignación por request y POST JSON de 20 a **19**
  (los umbrales nuevos), con 101–143k req/s en arm64.

**Los pendientes de la 1.8b-5, hechos en http primero (2026-11-09)**, para commitear la 2.0b-64 final. Después se
llevan a `core` como la 1.8b-6. El plan está en `~/.claude/plans/quiero-hacer-el-plan-refactored-cookie.md`.

- **El core:**
  - el mutex de cierre del `Socket`: `socket_close`, `socket_replace` y `socket_shutdown`;
  - el chequeo de inactivos, que hace los shutdowns fuera del lock de clientes;
  - la sincronización en `connection_connect`, sin el `sleep` de respaldo;
  - un bug que apareció de paso: los clientes con un connect fallido, o que nunca conectan, dejaban su fd abierto.
- **Los tests:**
  - el fuzzer `address`;
  - `test/allocations.sh`, que mide por conexión y por paquete de un handler;
  - los pares de proceso del balancer, `balancer/{reconnect,large,unavailable,concurrent,abandon}`;
  - `test_run ()` en los tests del servidor y de los peers, y los logs de las corridas que fallan en `repeat.sh`.
- **Los examples:** se portan los del balancer y el servicio con su `examples/app` (target `services`), el reloj
  portable de `benchmarks/bench.h`, el guard AVX2 de `base64.c` y `benchmarks/handler.c`.

El plan aprobado:

**Por qué:** antes de que `nightly` empiece su F3, `http` tiene que tener el core completo de la 1.8 hasta la b-5. Lo
que más le sirve a HTTP:
- el `Pool` sin un malloc por push: lo usan `http_response_get`, los multiparts, el JWT y los logs;
- el connect por dirección, las zonas y `sock_ip_equal` normalizado;
- el hilo de logs joinable;
- los handlers con jobs del pool.

**Las decisiones del usuario (2026-11-09):**

| Tema | Decisión |
|---|---|
| UDP | **Se porta también** (cambia la decisión de `branches.md` §5): los archivos se siembran completos y `http` no diverge del core |
| Siembra | Se copian los archivos del árbol de `core`, sin commits todavía, con la excepción de siembra de `manual-edits-only`; las mezclas y los cambios propios de http se hacen a mano |
| Validación | El gate del repo completo, sin despliegue en test (ese va con los commits) |
| `::1` | Todos los pares, también `web/*` y nginx, corren en las dos familias |
| Git | Ninguna acción: sin commits; lo que salga del gate de `core` se arregla en los dos lados |

**Las etapas:**

1. **La siembra desde `core`**, archivo completo:
   - `udp.{h,c}`, `network.{h,c}`, `connection.{h,c}`, `packets.{h,c}`, `client.{h,c}`, `auth.{h,c}`, `sessions.h`,
     `admin.c`, `socket.c`;
   - `collections/pool.{h,c}`, `threads/{jobs,worker,manager,thpool}.{h,c}`, `utils/log.c`, `version.h`;
   - lo que la diferencia contra `http` muestre que se tocó en la 1.8b-4 / b-5 sin partes web.

   Se reportan todos los archivos sembrados.
2. **Las mezclas a mano:**
   - `handler.{h,c}`: el de `core` más el bloque web (receive HTTP, contexto por hilo, 503, registro web);
   - `cerver.{h,c}`: más `cerver_create_web`, los casos `CERVER_TYPE_WEB` y `http.h`.

   El UDP y los web conviven en el switch por tipo.
3. **Lo propio de HTTP:**
   - **Buffers de ips:** cada llamada a `sock_ip_to_string_actual` en `http/` (`proxy.c`, los logs de acceso, el
     admin) pasa a buffers de `NETWORK_ADDRESS_STRING_SIZE`. Con una zona, un buffer de `INET6_ADDRSTRLEN` se
     desborda.
   - **`proxy.c`:** compara las direcciones con `sock_ip_equal`.
   - **El admin de http:** se revisa contra el `Worker` nuevo (`worker_get_state` público, hilo joinable).
   - **Los `Pool` de response, multipart y JWT:** se revisa si alguno dependía del orden FIFO.
4. **Los tests:**
   - los del core (`network`, `cerver/core`, `client/features`, `collections/pool`, `threads/{jobs,worker,manager}`,
     `utils/log`, `udp`, `cerver/peers`, el par `cerver/udp` y el fuzzer `datagram`);
   - `CERVER_TEST_ADDRESS` en los servidores y los clientes de los pares `web/*`: las URLs de IPv6 van con corchetes
     (`http://[::1]:7000`);
   - `integration.sh` en las dos familias, y nginx con su upstream en `CERVER_TEST_ADDRESS`.
5. **Los docs y la versión:**
   - `incompatibilities.md` (la entrada 2.0b-64 con las de la 1.8b-4 / b-5 que aplican);
   - `CHANGELOG.md` y la versión `2.0b-64`;
   - esta sección, `test/roadmap.md` y `CLAUDE.md`;
   - `branches.md` §5 en `core`.

**La verificación (el gate del repo):**
- gcc / g++ en los TYPEs, con los 6 warnings conocidos de `jwt/openssl.c`;
- `run.sh` normal, con ASan+UBSan, con TSan y con valgrind;
- integración × {IPv4, `::1`} × {normal, ASan, TSan, `COVERAGE=1`};
- fuzz de todos los targets × 30 s;
- nginx 1.31.6 y 1.30.6;
- `performance.sh`, con la meta de que GET siga en 2 y POST JSON baje de 20 por el `Pool`;
- `repeat.sh` de `test/bin/http`, `web/features` y `cerver/core`.

Cada test nuevo debe fallar contra la 2.0b-63.

#### 4.3.9 El cliente que se desconecta (Beta 2.0b-65) — aprobado e implementado, sin commits

**La decisión (2026-11-10):** el port de la 1.8b-7 y de las betas siguientes de la 1.8 espera hasta la beta que vaya
a salir a producción. Esta beta prueba qué hace cerver cuando un cliente HTTP se va en cualquier punto, en cuatro
formas (FIN, RST, half-close y desaparecer), también detrás de nginx con una y con dos instancias.

**La librería:**

- Las etapas (`HttpStage`: queued, request line, headers, body, upload, handler, response) se llevan en el
  `HttpReceive` y cambian en los callbacks del parser, del multipart y del envío.
- Los contadores separados de los errores del parser:
  - `n_aborted_requests[stage][reason]`: el cliente se fue, `closed` (un EOF) o `reset`;
  - `n_vanished_requests[stage]`: un timeout terminó la petición;
  - `n_failed_responses`: un envío falló. La petición queda en `RESPONSE_FAILED` y se cuenta en la etapa donde se
    notó: `handler` si no salió nada de la respuesta, `response` si ya había salido una parte.
- Las métricas `cerver_http_aborted_requests_total{stage,reason}`, `cerver_http_vanished_requests_total{stage}` y
  `cerver_http_failed_responses_total`. El JSON de admin y `http_cerver_all_stats_print ()` tienen todos los contadores.
- Los timeouts en milisegundos: `http_cerver_set_{headers,request,idle}_timeout_milliseconds ()`. Los setters de
  segundos se conservan. El de inactividad reemplaza los 5 s fijos del receive HTTP.
- El estado del cliente para el handler: `http_receive_get_client_state ()` (un `poll` con `POLLRDHUP` y un `recv`
  con `MSG_PEEK`, sin consumir datos) y `http_receive_is_client_gone ()`, con `http_cerver_set_half_close_is_gone ()`.
- El stream que falla pasa a `HTTP_STREAM_STATE_FAILED` y no manda nada más.
- Los uploads: una petición incompleta nunca deja archivos ni su directorio, y el directorio que queda vacío se
  borra.
- **Bugs de paso:**
  - el discard borraba el archivo ajeno con el nombre que una parte no pudo abrir;
  - un `recv` interrumpido por una señal terminaba la petición;
  - un nombre de upload que no cabía se truncaba;
  - un generador sin nombre guardaba en `uploads/`;
  - el `multipart_parser_init` y el `mkdir` del directorio generado no se revisaban;
  - el `100 Continue` que no salía se ignoraba.
- **Al backlog:** cancelar el handler cuando su cliente se va, y el `TODO` de autenticación de los archivos estáticos.

**Los tests:** la etapa J de `test/roadmap.md`:

- `test/http/disconnect.c`, la matriz;
- `test/disconnect.sh`, el nivel completo en las variantes;
- `test/web/disconnect.c` y `test/client/web/disconnect.c` con tres configuraciones de `test/nginx/`;
- tres tests de uploads en `test/http/receive.c`.

**La verificación:**

- la matriz completa en normal, ASan+UBSan y TSan, y la muestra con valgrind, en las dos familias;
- nginx 1.31.6 y 1.30.6 × 3 configuraciones × 2 familias;
- los mutantes de cada arreglo;
- el gate habitual;
- pycerver 1.1 contra la imagen devel;
- el servidor de test con cuatro de los servicios que usan cerver.

#### 4.3.10 El port de la 1.8 completa y los pendientes de la 2.0b-65 (Beta 2.0b-66) — implementado, sin commits

**La decisión (2026-11-11):** el port de la 1.8b-7, la 1.8b-8 y la 1.8b-9 (y los arreglos del release 1.8) se adelanta
a esta beta, que todavía no es la de producción. El core de `http` queda idéntico al de `core` salvo la parte web de
`cerver.{h,c}` y `handler.{h,c}`.

**El port:**

- El protocolo de 32 bytes en orden de red, el `route_id` con generación del balancer (cierra B9 en `http`), el
  serializador por esquema y sus objetos (`CerverSummary`, `SessionToken`, `ErrorMessage`, `FileHeader`).
- Los issues de la 1.8b-8: histogramas, `HandlerStats`, `RequestStats`, los handlers por request type, el balancer
  custom, `system.h`, los pools de paquetes por hilo, `files_copy*`.
- Game de la 1.8b-9, el `EINTR` en el receive, el thpool solo en THREADS para los cervers del protocolo (un cerver web
  lo crea con cualquier tipo de handler).
- **Cero warnings** con gcc, g++ (sin `-fpermissive`) y clang, en `test` y `development`, la librería, los tests, los
  examples, los fuzzers y los benchmarks, los vendorizados incluidos; `WERROR=1` en el CI, el job de clang, y
  `jwt/openssl.c` sin la API de `EC_KEY`.
- Los workflows con las actions de Node 24.

**Los pendientes de la 2.0b-65:**

- El valgrind del CI en `test_disconnect_responses`: las esperas del lote ×4 bajo valgrind.
- `test_disconnect_interrupted` bajo emulación amd64: el número de la llamada de `recv ()` se mide en tiempo de
  ejecución con un hilo que la espera.
- El send timeout por respuesta, en milisegundos: `http_cerver_set_send_timeout_milliseconds ()`; todos los envíos de
  una respuesta comparten un deadline, también en un socket bloqueante con un `SO_SNDTIMEO` más largo, y cada pieza de
  un stream tiene el suyo.
- La autenticación de los archivos estáticos: antes de buscar el archivo, con la ruta estática que lo tiene o con la
  primera protegida si ninguna lo tiene; `http_static_path_set_decode_data ()` y
  `http_static_path_set_authentication_handler ()`.
- `files_create_recursive_dir ()` (del core): un directorio que existe es éxito y una ruta que no cabe es error.

**Los tests:** `test_receive_static_*_authentication`, `test_server_response_send_timeout`, el thpool en
`test_server_poll`, `test/socket.c` y `test/files.c` del core, y todo lo de las tres betas de la 1.8 (game, schemas,
stress, histogram, system, los fuzzers `serializer` y `game`, los pares `cerver/game`, `cerver/schemas`,
`balancer/custom` y `examples/*`).

#### 4.3.11 La seguridad de JWT y JSON (Beta 2.0b-67) — implementado, sin commits

Con dos hallazgos del CI de la 2.0b-66 (PR #403): el `va_copy` de `cerver/config.h` que rompía `json_pack ()` /
`json_unpack ()` con clang en x86-64, y el send timeout de valgrind en `test/http/disconnect.c` (16 → 64 s).

**El diagnóstico (2026-11-11):** una auditoría del JWT (libjwt ~1.12 vendorizado, MPL-2.0) y del JSON (jansson ~2.13
vendorizado, MIT) encontró:

- **JWT:**
  - un desborde de 1 byte en `jwt_encode` con un token sin valores;
  - `http_cerver_auth_validate_jwt` lee fuera del string y crashea sin llave;
  - `bearer_len` / `json_len` reportan más bytes de los que hay;
  - el HMAC se compara con `strcmp`;
  - `jwt_decode` devuelve éxito sin verificar si falla la copia de la llave;
  - una llave vacía apaga la verificación;
  - nada revisa que la llave corresponda al algoritmo;
  - el PEM se re-parsea en cada petición.
- **JSON:**
  - el seed del hash es `time (NULL)` y se escribe sin sincronizar (los `HAVE_*` de upstream nunca se definen);
  - las respuestas JSON de cerver se arman con `printf` sin escapar;
  - cuatro helpers liberan el buffer que la respuesta todavía usa;
  - `json_dumpfd` nunca funciona;
  - el parser no tiene límite de memoria (50–70× el body);
  - el `strtod` depende del locale (un `assert` alcanzable);
  - toda la librería se exporta sin visibilidad.

**Las decisiones:** tres betas, una por sesión: **2.0b-67 la seguridad**, 2.0b-68 los objetos calientes (§4.3.12),
2.0b-69 el estilo (§4.3.13). Los archivos compartidos con `core` (`config.h`, `utils/base64.{h,c}`) se llevan a
`core` en la 1.8.2 (§4.3.14); el JSON se muda al core (issue #207) en la 1.9.

**El JWT:**

- El encode con los tamaños de `base64_encode_len ()`, sin `alloca`.
- La API de `auth.c`:
  - el prefijo `Bearer ` validado;
  - las llaves que faltan dan error;
  - un bearer o un JSON que no caben son un error;
  - el JSON con valor se arma con la librería.
- **La verificación:**
  - el HMAC se compara en tiempo constante (`CRYPTO_memcmp`) sobre la firma decodificada;
  - `jwt_decode` rechaza un algoritmo distinto al esperado antes de verificar;
  - el PEM se parsea una vez a un `EVP_PKEY` al cargar la llave;
  - la llave tiene que corresponder al algoritmo (HS con un secreto del tamaño del hash, RS con 2048 bits o más, ES con
    su curva), o `cerver_start` falla;
  - las llaves se borran con `OPENSSL_cleanse`;
  - `JWT_ALG_NONE` no se acepta en HTTP: `http_cerver_auth_set_jwt_algorithm ()` devuelve `u8`.
- **El parseo estricto:**
  - base64url canónico (`base64url_encode` / `base64url_decode`);
  - un tamaño máximo de token (2^13, configurable);
  - los nombres de algoritmo sensibles a mayúsculas;
  - el header y el payload son objetos sin llaves repetidas;
  - las firmas ECDSA salen con S bajo.
- **La expiración** (por default igual que antes):
  - `exp` requerido opcional;
  - un leeway en segundos;
  - `iss` / `aud` esperados opcionales;
  - un `nbf` que no es entero falla;
  - los valores enteros del token son `int64_t`.

**El JSON:**

- El seed con `RAND_bytes ()` al iniciar HTTP, con la versión atómica de `json_object_seed ()`.
- Las respuestas JSON de cerver con `json_pack ()` (con escape, los reales sin locale, `NaN` es error), dueñas de su
  buffer.
- Un presupuesto de memoria por hilo durante el parseo, proporcional a la entrada.
- El `strtod` y los reales con un locale "C" propio.
- `json_dumpfd ()`.
- Menores: la profundidad en el dump, el underflow, el error de UTF-8, el `i` de unpack fuera de rango, los overflows
  de tamaño, `json_print ()`.

**Los símbolos:**

- `CERVER_PRIVATE` es oculto (`-fvisibility=hidden`); los internos del JSON y del JWT pasan a `CERVER_PRIVATE` o
  `static`.
- Los `json_*` siguen públicos: la librería de auth de los servicios los usa.
- Los avisos de licencia de jansson y libjwt.

**Los tests:** cada arreglo con su test visto fallar contra la 2.0b-66; los fuzzers de JWT con HMAC, ES y el round
trip, y uno de la API de `auth.c`; el de JSON con los flags y pack / unpack.

#### 4.3.12 Los objetos calientes de HTTP (Beta 2.0b-68) — implementado

Las 19 asignaciones de POST JSON de `performance.sh`:
- 1 `HttpRouteFileStats` en cada petición (la única de GET);
- 2 del body (`String` + su reserva);
- 1 `HttpResponse` de ~16.7 KB que se limpia con `memset`;
- 1 `vasprintf` de la cabecera;
- 14 del `json_loads ()` del handler.

**El plan:**

- Los stats de archivos dentro de `HttpReceive` o en la arena (GET 1 → 0).
- El body en la arena hasta un tope, o en una caché por hilo de clases potencia de 2, con el patrón de los paquetes
  (`packets.c`): un puntero `__thread`, un destructor de `pthread_key` que vacía a la `FreeList` global, y límite 0
  con `CERVER_RECYCLE_DISABLED`.
- `HttpResponse` en una caché por hilo + `FreeList`, midiendo si la tabla de cabeceras (64 × 256 B) se puede achicar.
- La cabecera con `snprintf` en la arena.
- **Un A/B:** una caché por hilo por clases detrás de `jsonp_malloc` / `jsonp_free`. Se queda solo si mejora las req/s
  más que la dispersión, medido en x86 y aarch64.
- Los umbrales nuevos de `performance.sh`.
- Las issues #182, #328 y #145.

**Lo que se hizo (2026-11-11):**

- `http/recycle.{h,c}` (nuevo, privado): una caché por hilo de `HttpResponse` y de búferes en clases de 2^8 a 2^16,
  con el patrón de `packets.c` (`__thread`, `pthread_key`, `FreeList` compartidas, límite 0 con
  `CERVER_RECYCLE_DISABLED`).
- `HttpResponse` se recicla y lleva un `header_buffer` de 2^8 donde se escribe su cabecera cuando cabe (la sencilla, la
  de JSON y la de varias cabeceras): sin `calloc` ni `vasprintf`. La tabla de 64 cabeceras solo se limpia cuando se
  usó (`n_headers`), así que una respuesta reciclada no hace el `memset` de ~16 KB; achicar la tabla cambiaría la API
  de los tipos de cabecera y no hace falta.
- El body: su `String` en la arena de la petición y su búfer de una clase reciclada, reservado una vez desde el
  `Content-Length`.
- Los stats de archivos de la petición en la arena del hilo.
- **Resultado:** GET 1 → 0 y POST JSON 19 → 14 asignaciones por petición (las 14 son del `json_loads ()` del
  handler).
- **Las issues:** #182 ya lo resolvía la arena del hilo (`http_receive_create_arena`), #328 el pool de `MultiPart`
  (`multi_parts_pool`, con sus campos en búferes fijos) y #145 la `FreeList` de `CerverReceive` (`handler.c`).
- **El A/B de `jsonp_malloc` no se hizo:** el búfer de `json_dumps ()` sale de `jsonp_strdup ()` y quien lo recibe lo
  libera con `free ()` (las respuestas, admin, el árbol, auth, la librería de auth de los servicios y los handlers), así que una caché por clases
  necesita un prefijo de tamaño que rompería esos `free ()`. Queda para el allocator propio del JSON (backlog,
  «Implementaciones propias en lugar de los vendorizados»). Además la Mac estaba cargada por otra sesión: x86 y la
  dispersión de las req/s quedan pendientes.

#### 4.3.13 El estilo de JWT y JSON (Beta 2.0b-69) — implementado

Las convenciones de cerver completas en el código vendorizado:

- **Los nombres:** palabras completas (`strbuff`, `new_thing`, `js`, `hdr`, …).
- **El flujo:** helpers estáticos en lugar de los `goto` y de los macros con `return` (`SIGN_ERROR`, `VERIFY_ERROR`,
  `APPEND_STR`).
- **El formato:** constantes nombradas, `#pragma region`, la línea en blanco después de `{`, los guards
  `_CERVER_HTTP_JSON_*_H_`.
- **El JWT:**
  - `JWT_ALG_MAP` con el digest y el tipo de llave en lugar de los seis `switch`;
  - sin `jwt/config.h`, sin los `pfn_*` y sin el bloque de OpenSSL < 1.1.
- **Lo que se conserva:** los headers de licencia y el lookup3 de Bob Jenkins.
- **La validación:** objetos idénticos donde el estilo no cambia código.

**Lo que se hizo (2026-11-11):**

- **El JWT completo:** `jwt.c` reescrito con el estilo de cerver (nombres completos, regiones, constantes con nombre
  para los claims y los headers, helpers de los valores de JSON que comparten los grants, los headers y la
  validación, `jwt_dup ()` sin `goto`, `jwt_validate ()` en tres helpers); sin `jwt/config.h` ni los `pfn_*` (nunca se
  podían fijar: no había `jwt_set_alloc ()`); `jwt_t.key_length`, `jwt_valid_t.headers` y `required_grants`. Los
  `switch` del algoritmo ya los había quitado la tabla de `jwt/key.c` (2.0b-67); el de `alg.c` es el del X-macro.
  El bloque de OpenSSL < 1.1 ya no existía desde la 2.0b-66.
- **El JSON:** `value.c` y la tabla de `hashtable.c` reescritos (el lookup3 igual); **ningún `goto` queda en el
  JSON**: los 43 de `json.c` (el lexer, el parser, `pack_*` y `unpack_object`) pasaron a helpers; sin los
  `JSON_HAVE_*` ni `JANSSON_USING_CMAKE`; los parámetros de `value.h` y `private.h` con nombres completos.
- **La validación:** los símbolos exportados son idénticos a los de la 2.0b-68 y `internal.o` (solo macros) compila
  al mismo código; los demás archivos cambian código y los cubren los tests de JSON y JWT y su fuzz de 300 s.
- **Para la 2.0b-73:** los nombres del resto de `json.c` (`s`, `c`, `ap`, `fmt`, `strbuff`, `pos`, `str`, `len`, …:
  unos 800) y los de `json.h`, que van juntos (la 2.0b-70 es el port de la 1.8.1, §4.3.14; la 2.0b-71 y la 2.0b-72
  son los arreglos de la revisión de la respuesta y de la recepción, §4.3.15 y §4.3.16).

#### 4.3.14 El port de la 1.8.1 (Beta 2.0b-70) — implementado

Que `http` sea la rama con el código más actualizado: todo lo de `core` que faltaba aquí.

- **La 1.8.1:** los 20 arreglos que salieron al documentar el core en el wiki (el socket que se cerraba dos veces, los
  datos de los handlers, los handlers múltiples directos y sus límites, los setters, el id de sesión con
  `getrandom ()`, los tipos de eventos y errores fuera de rango, los argumentos de los eventos con drop, el aviso de
  teardown, los eventos que nunca se disparaban, `AuthData.data`, admin, la conexión, `file_read ()`,
  `c_string_concat_safe ()`), sus tests, `examples/start.c` con su par y los examples que liberan un cerver que no
  arrancó con `cerver_teardown ()`.
- **Lo propio de `http`:** los examples y servidores web con `cerver_teardown ()`; un cerver web no manda el paquete
  de teardown del cerver a sus conexiones HTTP; el README de la 2.0; `start.md`, `build.md` y `docs.yml` borrados
  (la documentación es el wiki).
- **Lo que `core` llevaba adelante:** los saltos de línea finales de los Dockerfiles y scripts, `coverage.sh` con
  `COVERAGE=1`, `test.sh` con `allocations.sh`, `uninstall.sh` y el rpath de los benchmarks (en `BENCHLIBS` del
  `makefile`); en `scheduled.yml`, TSan sobre `client/features`, `client/files` y `cerver/lobby`, los pares
  `balancer/round_robin` y `balancer/handler_id`, y `cerver/core` ×100; el target `services` antes de `client`.
- **La carrera de `cerver/peers`** (el CI del PR #408 de la 1.8.1, la falla no reproducida de la 1.8b-5): un peer UDP
  que se borraba bajaba `udp_peers_count` antes de restar sus estadísticas, y `test_peers_auth_failed` esperaba el
  conteo y leía `current_n_hold_connections` sin esperar. Las estadísticas van antes del conteo, que se publica con
  release y se lee con acquire, y el test espera la estadística. Igual que en `core` (la 1.8.2).
- **Lo que baja a `core` en la 1.8.2:** `config.h` (`CERVER_HIDDEN`, `<stdarg.h>`), `utils/base64.{h,c}` con sus
  tests, `.codecov.yml`, `.gitignore`, `make clean-tests` en `beta.yml` y `production.yml`, los espacios al final
  del `makefile`, y los comentarios corregidos en el port (`cerver_set_sessions ()`, `cerver_handlers_add ()`).

#### 4.3.15 Los arreglos críticos de la respuesta y de la recepción (Beta 2.0b-71) — implementado

Lo que encontró una revisión de la respuesta y del camino de recepción, lo grave y sin cambios de firma, cada arreglo
con un test que falla sin él.

- **Una cabecera de respuesta que no cabe se rechaza.** Una cabecera vive en un slot de `HTTP_HEADER_VALUE_SIZE`
  (256) bytes y su largo era lo que `snprintf ()` habría escrito, no lo que cabía: al compilar el header se copiaban
  esos bytes desde el slot y lo que seguía en memoria salía al cliente. Se llegaba sin autenticación con un preflight
  de un origen permitido y un `Access-Control-Request-Headers` largo, y con cualquier cabecera propia de más de ~240
  bytes. Ahora la línea se arma aparte y solo se copia cuando cabe entera; si no, la función regresa 1, la respuesta
  conserva la cabecera que tenía y queda un warning. Un valor formateado que no cabe en `HTTP_HEADER_ACTUAL_SIZE`
  también se rechaza (el `Location` de un redirect se cortaba en silencio). Los valores largos y las cabeceras
  repetidas no entran en la 2.0: son de la lista de cabeceras de la 2.1.
- **`Range`.** `bytes=-500` (el rango de los últimos bytes) y `bytes=-` llegaban a `atol (NULL)` en el camino de
  video, y un valor corto se leía más allá de su fin. Un parser propio: solo es un rango el que empieza en una
  posición (`bytes=N-`, `bytes=N-M`, el primero de una lista); lo demás se ignora y el archivo se sirve como sin
  `Range`. El rango de los últimos bytes se soporta en la 2.0b-72.
- **El query y los formularios.** Se decodificaban antes de partirse en `&` y `=`, así que `?q=a%26admin%3Dtrue` daba
  `q=a` y `admin=true`. Ahora se parten con los separadores del texto original y después se decodifica cada llave y
  cada valor en su propia memoria.
- **Los fuzzers** se detienen en el primer comportamiento indefinido que encuentra UBSan
  (`-fno-sanitize-recover=undefined` y `UBSAN_OPTIONS` en `test/fuzz.sh`): antes seguían y pasaban.

#### 4.3.16 El resto de la revisión (Beta 2.0b-72) — implementado

- **Los trailers** de un body chunked cuentan contra `max_header_size` y `max_headers` (431): no tenían límite, así
  que un body podía ir seguido de trailers sin fin. Siguen sin guardarse. **Las extensiones de chunk** no tienen
  callback en este parser: las acota el timeout de la petición, que ahora tiene default.
- **Una cabecera conocida repetida** se une en memoria que crece por un factor (`HTTP_HEADER_VALUES_GROWTH`, con la
  capacidad en `String.max_len`): el valor unido se copiaba otra vez en cada repetición y la arena de una petición
  usaba cientos de veces los bytes de sus cabeceras.
- **Los espacios y tabs finales** del valor de una cabecera se quitan al cerrarla (`http_header_value_length ()`).
- **Cambios de comportamiento** (cada uno en `incompatibilities.md`):
  - el default de `request_timeout` pasa de 0 a 300 s, para que un body que gotea no retenga su worker para siempre;
  - una cabecera que no es de las conocidas cabe hasta `http_cerver_set_max_custom_header_size ()`, por default
    8 KiB en lugar de 512 bytes fijos (`baggage`, `tracestate`, las de un proxy);
  - un target en forma absoluta (`GET http://host/path`) se rutea por su path y el fragmento no entra en la ruta ni
    en el query (`http_receive_target_origin_length ()`);
  - `bytes=-N`, el rango de los últimos bytes, con `HTTP_RANGE_TYPE_SUFFIX` y su caso en el camino de video.
- **Tests y CI:** el fuzz largo de `scheduled.yml` es un job por target, con su tiempo máximo y los artefactos
  siempre; `test/performance.sh` falla si el servidor o la carga fallan y cuenta las asignaciones de 1024 peticiones
  sin redondear (GET 0, POST JSON 14 exactas); los objetos de los tests, los examples y los benchmarks se recompilan
  cuando cambia un header que incluyen.
- **Lo que queda de la revisión para después:** el rango que no cabe en el archivo y el rango completo que manda un
  byte menos en el camino de video; una cabecera desconocida con un nombre de 256 bytes o más sigue siendo 431.

### 4.4 Fase 4 — Núcleo event loop (versión mayor 3.0, para después)

Es la implementación mayor. Llega cuando las Fases 0–3 estén estables en producción.

- **Un epoll no bloqueante por worker**, con `SO_REUSEPORT` y `accept4 (SOCK_NONBLOCK | SOCK_CLOEXEC)`. Reemplaza el
  accept bloqueante, el modo `POLL` y el hilo por conexión.
- **Una máquina de estados por conexión** con un buffer reutilizable: leer cabeceras, leer body, despachar, escribir,
  idle.
- **Rueda de timers**: timeouts de cabeceras, body, idle y petición.
- **Keep-alive real.** Entonces `HTTP_RESPONSE_CONNECTION_CLOSE_HEADER` pasa a ser condicional: `Connection: close`
  solo cuando se va a cerrar. Hay que reiniciar `HttpReceive` / `HttpRequest` entre peticiones (hoy no se reinician:
  `HttpReceive.keep_alive`, `include/cerver/http/http.h:609`, nunca se activa).
- **Un pool acotado de handlers bloqueantes, separado del I/O.** Es indispensable para Python, donde el GIL serializa
  los handlers. Tiene backpressure: si el pool y su cola están llenos, se responde 503 sin ocupar un hilo de I/O.
- `writev` y `sendfile` no bloqueantes. Respuestas diferidas desde otros hilos, con un ciclo de vida seguro.
- TLS en proceso (OpenSSL ya se enlaza, hoy solo para JWT) y, más adelante, HTTP/2.
- **WebSocket** (movido de la Fase 3b): en el modelo de un hilo por conexión, cada WebSocket ocuparía un hilo del
  thpool toda su vida. Con el event loop es una conexión más. Las rutas con ese modifier responden 501 hasta entonces.
- **Una ruta de healthcheck fuera del pool** (movida del backlog): hoy, con la política `wait`, `/version` espera en
  la cola y el contenedor queda `unhealthy` mientras dura la saturación.
- **pycerver 1.0** alineado con la API 3.0.
- **La migración completa, sin retrocompatibilidad:**
  - los 47 servicios registran sus rutas con grupos y endpoints;
  - se quitan `http/compatibility.c` y la API `http_route_*` vieja (`HttpRoute`, `http_cerver_route_register`,
    `http_route_child_add`, los params solo por índice);
  - pycerver y la librería de los servicios quitan sus bindings viejos (sus `*_route_create`).

  En la 3.0 también se puede rediseñar la firma del handler (un contexto único en lugar de `(HttpReceive *,
  HttpRequest *)`), porque todos los servicios se migran a la vez.

### 4.5 Fase 5 — En cada fase

- **pycerver:** cada cambio de API, struct o firma lleva su binding en el módulo espejo (`py-cerver/cerver/…`), con
  `argtypes` y `restype` verificados contra el header. Se verifica con `import` en la imagen devel.
- **Versión:** el commit dedicado "Updated version to Beta 2.0b-N" actualiza `version.txt`,
  `include/cerver/version.h`, `ARG CERVER_VERSION` del `Dockerfile` y `cerver-install.sh`, y reemplaza
  `CHANGELOG.md`.
- **Validación devel** en test (§6).
- **Documento de contexto**, fuera de este repositorio.

### 4.6 Resumen de prioridades

| Prioridad | Qué | Por qué |
|---|---|---|
| 1 | Fase 0 | sin tests confiables, ni sanitizers, ni la cadena devel, ninguna otra fase se puede validar |
| 2 | Fase 1 (body y seguridad) | es el bug que todos los servicios pagan con el buffer, y hay crashes y escrituras remotas |
| 3 | Fase 2 (thpool, apagado, collections) | el proxy de inferencia y los handlers síncronos agotan el pool; el rolling deploy necesita drenado |
| 4 | Fase 3 (rutas y HTTP) | las ~500 rutas de un servicio y las 256 de otro en match lineal, la trampa del orden, 405 / `PATCH` / `HEAD` |
| 4b | Fase 3b (chunked, streaming, `Date`, ETag, compresión, request id, métricas, CORS, la IP real) | lo que completa HTTP/1.1 detrás de nginx antes del event loop |
| 5 | Fase 4 (event loop) | el techo de rendimiento, cuando lo anterior esté estable |

---

## 5. Plan de tests

### Lo que hay

- **Unit:** un binario por carpeta, en espejo de `src/cerver/` (`test/bin/connection`, `files`, `handler`, `http`,
  `json`, `jwt`, `network`, `packets`, `threads`, …), más `client/lifecycle` y `client/features`, y
  `test/bin/faults`, que hace fallar una asignación o un hilo y vigila los `free ()`. No hay framework: `test/test.h`
  define macros `test_check_*`. Los corre `test/run.sh`.
- **`test/app`:** una librería compartida de handlers, rutas, usuarios y auth.
- **Integración:** pares servidor / cliente, en IPv4 y en `::1`:
  - TCP: `test/cerver/*` contra `test/client/*`;
  - HTTP: `test/web/*` contra `test/client/web/*`, con libcurl.

  Los corre `test/integration.sh` en la imagen de `Dockerfile.test`, sin sanitizer o con el de `SANITIZER`
  (`address,undefined` o `thread`), y con `COVERAGE=1`.
- **`benchmarks/`:** `http-parser.c` (el parser con callbacks vacíos), `base64.c` y `web.c` (libcurl contra
  `localhost.com:8080`).

### Estado (la suite de tests)

Las Fases 0–3 y la suite de tests cubrieron casi todo lo que esta sección listaba como hueco: el parseo HTTP de
punta a punta, el árbol de rutas, multipart, el cerver TCP en proceso, el ciclo de vida del cliente, los sanitizers en
la integración, el fuzzing, la regresión de rendimiento y nginx delante. El detalle, lo que quedó pendiente y los bugs
que encontró están en [`test/roadmap.md`](test/roadmap.md).

### Tests nuevos

**Unit:**

| Test | Fase |
|---|---|
| `pool` concurrente (el arreglo de `pool_push`) | 0 |
| Feeder split-buffer del parser en todos los offsets, y 1 byte por `recv` | 1 |
| Pipelining, cabeceras duplicadas, Authorization corto, `..` en estáticos, cada límite | 1 |
| Invariantes de dlist, AVL aleatorio con verificador, colisiones de htab y reutilización de fd | 2 |
| `pool` / `queue` con 8 hilos × 1 M operaciones; ráfaga de thpool; destroy con la cola llena | 2 |
| Tabla de match de rutas, errores de registro, 405 / `HEAD` / `OPTIONS` / `PATCH` | 3 |

**Integración y estrés** (en Docker, contra `test/web/*` y los ejemplos):
- wrk o h2load con 1 k conexiones: 0 respuestas no 2xx y 0 RST;
- **nginx delante** como proxy, la regresión del 502 (con la configuración de `nginx/` del repo);
- slowloris (1 byte cada 4 s), lector lento (nunca lee la respuesta), RST del cliente a mitad de la respuesta
  (`SIGPIPE`);
- body de 100 MB y cada límite;
- multipart: sin boundary, boundary partido entre lecturas, filename vacío, filename con `../`, archivo de destino
  existente;
- `ulimit -n 64` (`EMFILE`), SIGINT bajo carga (drenado).

**Fuzzing:** harnesses de libFuzzer para http_parser con los callbacks de cerver, multipart, `http_url_decode`, el
loader JSON, el decoder JWT y el match de rutas.

**Benchmarks:**
- ampliar `benchmarks/` con wrk contra `examples/web/web.c`;
- una línea base por fase (req/s, p50 / p99, `malloc` por petición);
- h2o y drogon con el mismo hardware como referencia.

**Convenciones adoptadas del backend:**
- cada bug arreglado lleva su test;
- cada suite documenta "los bugs que la suite fijó" y "los huecos de cobertura";
- nunca se finge el framework nativo.

---

## 6. Workflow de validación devel

Es la generalización del workflow con el que se encontró y validó el 502 de un servicio de producción.

### 6.1 Imágenes

1. **Base devel, solo local:** el `devel.sh` de la imagen de los servicios construye su imagen base devel.
   - `docker build --platform=linux/amd64` con build contexts de las copias locales de cerver, de la librería de auth
     de los servicios y (desde la Fase 0) de pycerver.
   - `Dockerfile.devel` compila cerver con `make TYPE=${CERVER_TYPE} DEFINES="${CERVER_DEFINES}"` (por omisión `beta` y
     `-D _GNU_SOURCE`; los defines de debug solo para depurar) y la librería de auth con `TYPE=production`, sobre
     `gcc:13.4`. El runtime es `python:3.12.10-slim-bookworm`.
2. **Imágenes de servicio:** `FROM` la imagen base devel, construidas y empujadas desde la Mac con `devel.sh` como
   `…/<servicio>:devel` en el registro de imágenes.
   - El servicio de fotos y el proxy de inferencia ya tienen su `Dockerfile.devel` y `devel.sh`.
   - El servicio de encuestas los recibe en la Fase 0.

### 6.2 Gate local

- Unit tests de cerver en Docker: `make TYPE=test && make TYPE=test test && bash test/run.sh`. Desde la Fase 0, también
  con `SANITIZER=address` y `SANITIZER=thread`.
- Las suites de cada servicio en su imagen: `tests/build.sh`, luego `./run.sh` (`unit`, `integration`).
- Para el servicio de fotos, además: su `./run.sh e2e` con un directorio local de fotos.
- `python -c "import cerver, cerver.http"` en la imagen base.

### 6.3 Despliegue en test (el servidor de test de los servicios)

- El acceso al servidor de test está en los documentos de los servicios, fuera de este repositorio.
- Autorizado: diagnóstico (logs, contadores, tcpdump, py-spy) y desplegar el servicio de fotos y el proxy de
  inferencia. **Desplegar el servicio de encuestas requiere autorización explícita.** nginx, la restauración de test y
  lo demás los decide el usuario.
- Por cada réplica, una por una y **sin `sudo`**:
  1. `docker compose -f <compose> [-f <override devel>] pull <réplicas>`
  2. `docker compose -f <compose> [-f <override devel>] up -d --no-deps --wait --wait-timeout 600 <réplica>`
- Composes:
  - el servicio de fotos: su compose de test;
  - el proxy de inferencia: su compose de test con su override `devel`;
  - el servicio de encuestas: su compose de test con un override `devel` nuevo, que solo cambia `image`.
- Confirmar en el log de arranque de cada réplica la configuración de cerver y, en el servicio de fotos, su modo de
  estrés.

### 6.4 Escenarios por servicio

| Servicio | Escenario | Criterio |
|---|---|---|
| **El servicio de fotos** | El reproductor (`burst.py`: 8 hilos con `threading.Barrier`, una `requests.Session` por hilo, un `POST …/:id/delete`; 404 = atendida, 502 = reset), por nginx y directo a una réplica | 0 resets |
| | `tcpdump -i any` en el namespace de la réplica | SYN = POST (una conexión por petición), 0 RST del servicio |
| | su prueba de estrés `peak` (y `headroom`, `breakpoint`, `window` cuando se decida cómo medir la latencia) | 0 errores. p95 del servidor ≤ 3 s y ≤ 5 s en sus dos subidas. Limpieza con `failed 0` |
| **El servicio de encuestas** | Un cliente que fuerce cortes de `recv`: cabeceras y body en escrituras separadas, `send` de pocos bytes, cabeceras de más de 4 KB, `Transfer-Encoding: chunked`, el flujo `/upload/start` → `/chunk` → `/end` con imágenes reales | antes de la Fase 1 reproduce el bug; después de la Fase 1 pasa **con cualquier `CERVER_RECEIVE_BUFFER_SIZE`** (1024 / 4096 / 8192 / 16384) |
| **El proxy de inferencia** | Saturar el pool con peticiones de larga duración (más concurrencia que hilos más cola) | antes de la Fase 2: medir los hilos desprendidos (`/proc/<pid>/status` `Threads`) y la latencia. Después: el número de hilos queda acotado y el exceso recibe 503 |
| Todos | `docker stop` de una réplica bajo carga | después de la Fase 2: 0 peticiones cortadas, `Done!` en el log |

### 6.5 Evidencia

- Restar dos tomas de `/proc/net/netstat` y `/proc/net/snmp` (`TCPAbortOnData`, `ListenOverflows`, `OutRsts`).
- `grep -c 'Connection reset by peer'` en el error log de nginx (`entry-nginx-1`).
- `docker stats` y `top -H`.
- py-spy desde el host (el contenedor no tiene `CAP_SYS_PTRACE`):
  - instalación: `docker exec <réplica> pip install py-spy`;
  - ejecución: `sudo -n /proc/<pid>/root/usr/local/bin/py-spy record --pid <pid del host> --duration 60 --rate 100 --nonblocking --gil --format raw`.
- Las capturas y los perfiles se lanzan con `setsid timeout N` y se borran de `/tmp` al terminar.

### 6.6 Restauración

- El servicio de fotos sin modo de estrés, con su script de despliegue de test.
- El proxy de inferencia sin el override devel.
- El servicio de encuestas a `:test`.

Las decisiones de restauración son del usuario.

### 6.7 Sutilezas operativas conocidas

- La Mac no tiene `timeout`: ponerlo solo del lado remoto.
- La shell remota es zsh: una variable con espacios no se separa en palabras.
- Separar el despliegue de los pasos posteriores y comprobar el estado con `docker inspect` (una conexión remota de
  despliegue se quedó colgada una vez).
- No filtrar contenedores con un `grep` del nombre del servicio: el registro de imágenes lleva el mismo nombre.
- Usar siempre `tcpdump -i any`: el orden de las interfaces cambia al redesplegar.
- Para contar conexiones reutilizadas, comparar SYN contra POST, no agrupar por puerto.
- El p95 de Locust desde la Mac incluye la subida por su red (~13 s contra ~1 s en el servidor): juzgar con
  `server.py`, o correr desde una VM cercana.
- `smoke` casi no tiene concurrencia: no prueba nada del manejo de conexiones.

---

## 7. Convenciones

### Las de cerver (se conservan)

- **Estilo:**
  - tabs, espacio antes de los paréntesis de llamada (`foo (bar)`);
  - bloques `#pragma region` / `#pragma endregion`;
  - casts `(void)` en los retornos ignorados;
  - comentarios `//` cortos;
  - el espacio antes de los paréntesis aplica en todos los archivos, vendorizados incluidos; las excepciones son el
    nombre de una macro con parámetros en su `#define NAME(x)` y las tablas X-macro (`XX(...)`, `*_MAP(XX)`), cuyo
    texto se convierte en string con `#`.
- **Constantes y funciones (2026-11-04, código nuevo; el resto del codebase se migra después):**
  - nada de valores literales dentro de las funciones: tamaños, longitudes, prefijos, separadores y timeouts son
    constantes con nombre (`#define` en el header o `static const` al inicio del archivo), por ejemplo
    `HTTP_ERROR_BUFFER_SIZE` en lugar de `char error_buffer[64]`;
  - los cuerpos de los `if` y los `case` quedan cortos: si una rama necesita sus propias variables o más de un par de
    sentencias, pasa a una función `static` dedicada.
- **Headers:**
  - `include/cerver/` es espejo uno a uno de `src/cerver/`;
  - funciones públicas con `CERVER_EXPORT` / `CERVER_PUBLIC` y declaraciones dentro de `extern "C"`.
- **Enums con X-macro `*_MAP (XX)`:** se extiende el mapa, no el enum.
- **Retornos:**
  - `u8` / `int` con 0 = éxito y 1 = error;
  - NULL en los punteros.
- **Nombres:**
  - `x_new` reserva y pone defaults;
  - `x_create` es new más configuración;
  - `x_delete (void *)` tiene la forma de un callback de destrucción;
  - `x_init` / `x_end` arrancan y terminan;
  - `_unsafe` significa sin lock;
  - `_internal` / `_actual` son internas;
  - `_drop` cierra y borra;
  - `_reference` evita copias.
- **Logs y debug:**
  - `cerver_log*`;
  - defines de debug y estadísticas por módulo (`CERVER_DEBUG`, `HANDLER_DEBUG`, `CONNECTION_DEBUG`, `SOCKET_DEBUG`,
    `HTTP_*_DEBUG`, …), que activa `TYPE=development`;
  - los errores reales se loguean siempre.
- **Compilación:**
  - compila como C11 (`-Wpedantic -pedantic-errors`) y como C++11 (`-fpermissive`);
  - los atómicos se escriben con `__atomic_*`.
- **Vendorizados** (`http_parser.c`, `http/json/`, `http/jwt/`): no se reestilizan.

### Las adoptadas de las convenciones de los servicios

- **Nombres:**
  - palabras completas, sin abreviaturas, en defines, logs, nombres y paths (`SOCKET_DEBUG`, `error_buffer`). Los
    nombres upstream existentes (`dlist`, `cr`) se dejan;
  - enums nuevos que empiezan en `*_NONE = 0` y terminan en `*_MAX` (el máximo real + 1);
  - singular para un elemento y plural para colecciones.
- **Tests:** un test por cada bug arreglado, y cada suite documenta "los bugs que fijó" y "los huecos de cobertura".
- **Commits y versiones:**
  - commits con verbo en pasado, sin prefijos, uno por cambio ("Added …", "Fixed …", "Refactored …"), con la línea
    correspondiente en `CHANGELOG.md` **solo** en el commit de versión;
  - nunca se sube la versión sin una instrucción explícita.
- **Documentación de sesión:** un documento de contexto por sesión, fuera de este repositorio (goal,
  motivación, decisiones, lo encontrado, lo trabajado, cómo seguir, sutilezas y referencias), y este roadmap como plan
  vivo: cada fase actualiza su estado aquí.

---

### 8.8 La línea 2.1

> El plan de trabajo de la línea experimental de cerver: el event loop con epoll, el keep-alive real y los pools de
> handlers separados del I/O. Después, llhttp, WebSocket, la auth asíncrona, TLS y HTTP/2.
>
> | | |
> |---|---|
> | **Fecha** | 2026-11-08 (F0); 2026-11-11 (F2 adelantada; F6a, WebSocket completo sobre hilos); 2026-11-12 (el diseño de F8 y F9; el merge de la 2.0b-70); 2026-11-13 (F1; los arreglos de la revisión, §8.4.12); 2026-11-14 (la estructura y la documentación; F3, el event loop) |
> | **Rama base** | `http` en la 2.0b-61; mergeada hasta la 2.0b-70. Desde la 2.1b-15 `nightly` no mergea `http`: sus arreglos se portan a mano |
> | **Ramas** | `nightly` (desarrollo) y `nightly-beta` (las betas 2.1b-N) |
> | **Estado** | F0 publicada (2.1b-7); F2, llhttp, la 2.1b-8 (§8.4.2); F6a, WebSocket sobre hilos con el cliente, la 2.1b-9 (§8.4.6); el merge de la 2.0b-66 a la 2.0b-70, la 2.1b-10; F1, la respuesta estructurada y la recepción por petición, la 2.1b-11 (§8.4.1); los arreglos de la revisión de la 2.1b-10, la 2.1b-12 y la 2.1b-13 (§8.4.12); la estructura, la documentación y la licencia de `labs`, la 2.1b-14; F3, el event loop cerrando por petición, la 2.1b-15 (§8.4.3); F4, el keep-alive, la 2.1b-16 (§8.4.4); F5, los pools, health y las métricas, la 2.1b-17 (§8.4.5); los arreglos de la auditoría de las otras líneas, la 2.1b-18 (§8.4.13); F4b, la 2.1b-19; la sincronía, la 2.1b-20; F6b, la 2.1b-21 (§8.4.6); F8a, TLS sobre hilos y en los clientes, la 2.1b-22 (§8.4.8.11); F8b, TLS en el loop, la 2.1b-23 (§8.4.8.12); F7, la auth asíncrona, la 2.1b-24 (§8.4.7.1); el TLS de cada listener, la 2.1b-30 (§8.4.8.13) |

**Las citas `archivo:línea`:**

- son relativas a `src/cerver/` salvo que se indique otra cosa;
- corresponden a `http` en la 2.0b-60;
- cada fase mueve las líneas, así que se re-verifican antes de tocar cada zona.

---

### 8.1 Visión y principios

**`http` / `http-beta` es la línea estable.** Recibe arreglos de bugs y de rendimiento, sin breaking changes.

**`nightly` es un desarrollo aparte** para funcionalidad más radical: cambia el modelo de I/O del core HTTP. Por eso
pasa un gate más estricto (§8.5), y llega a la línea estable solo cuando se integra a `http` como la 2.1.

Los principios de cerver se conservan: ligero, enfocado al rendimiento y personalizable. Se suman:

1. **El mejor framework antes que la compatibilidad.** `nightly` puede romper la API y la ABI cuando el cambio lleva
   a un mejor diseño; cada ruptura va a `incompatibilities.md` con la beta que la trae, y los bindings se actualizan
   en la misma fase. Lo que sí se conserva:
   - el modelo nuevo es un handler type nuevo (`CERVER_HANDLER_TYPE_EVENTS`), opt-in y solo para `CERVER_TYPE_WEB`;
   - se conservan THREADS, la API vieja (`http_route_*` y la capa de compatibilidad), la firma del handler
     `(const HttpReceive *, const HttpRequest *)` y el protocolo TCP;
   - la API vieja y THREADS para web quedan **obsoletos en 2.1** (warning al registrar) y se quitan en una 2.x
     posterior.
2. **Un hilo solo para trabajo.** Ningún hilo espera por la red: ni por cabeceras, ni por un body lento, ni por una
   conexión ociosa. Los hilos del pool solo corren la auth y los handlers.
3. **Cada salto reutiliza su conexión:** proxy → aplicación y aplicación → aplicación.
4. **La saturación es explícita.** Esperar no cuesta un hilo, y cada espera tiene un timeout y un 503 con
   `Retry-After`.
5. **Probado en los dos modelos.** Cada test de HTTP corre en THREADS y en EVENTS.
6. **La 3.0 es otro cerver**, fuera de este roadmap. Todo HTTP es 2.x.

### 8.2 Lo que fija la prioridad

- **La saturación con THREADS:** cada conexión en espera necesita un hilo o un lugar en el backlog del kernel. Con
  handlers lentos, el backlog se desborda (`ListenOverflows`) aunque el proceso tenga CPU libre.
- **El healthcheck** espera en la misma cola que los handlers más lentos: bajo saturación, una aplicación sana se ve
  caída.
- **Una conexión TCP nueva por petición en cada salto:** el `keepalive` de un proxy no sirve si cada respuesta dice
  `Connection: close`.
- **Las rutas lentas y las rápidas comparten slots:** un handler de minutos ocupa los mismos hilos que una consulta de
  milisegundos.
- **Un handler que no responde** cerraba la conexión vacía y el proxy daba 502. Se arregló en la 2.0b-61 en `http`
  (500 + close).

### 8.3 Estado actual: el modelo de I/O de un cerver web (`http`, 2.0b-60)

**Una conexión = un job del thpool, de principio a fin:**

- `cerver_register_new_connection_normal_web` (`handler.c:2581-2615`) encola `cerver_receive_http_work` con
  `thpool_add_work_with_reject`. Con la cola llena: 503 no bloqueante y cierre.
- **Ninguna conexión web entra al `poll`:** POLL y THREADS solo difieren en el accept. POLL acepta en su loop
  (`handler.c:3341-3349`) y THREADS en `cerver_threads` (`:3574`). En los dos, `cerver_accept_wait_space` bloquea el
  accept con la política `wait`.
- **`cerver_receive_http` (`handler.c:2174-2366`):**
  - toma el `HandlerThreadContext` del hilo (arena + buffers de tokens, `handler.c:2374-2462`);
  - pone `SO_RCVTIMEO` de 5 s, ajustado por la deadline de cabeceras (`:1907-1932`);
  - hace `recv` bloqueante (`:1979`) y alimenta `http_receive_handle` (`http/http.c:4571-4594`).
- **El handler corre dentro del parser:** `on_message_complete` (`http/http.c:4427-4449`) despacha. La endpoint corre
  middlewares before, handler, middlewares after y el fin de stream (`:3683-3700`), y después `http_parser_pause`.
- **El cierre llega al terminar el handler, no al responder:** `HPE_PAUSED` → `http_receive_close` (`:4488-4507`):
  `shutdown (SHUT_WR)`, drenado de hasta 64 KiB, `connection_end`. Después, el log y los stats, `connection_drop`,
  `http_receive_delete` y `arena_reset`, una vez por conexión (`handler.c:2281-2353`).
- **`Connection: close` va compilado en cada respuesta:** en `http/response.c`, en el 503 estático de
  `include/cerver/http/response.h` y en las respuestas compartidas de cerver.
- **`HttpReceive.keep_alive` siempre es falso** (`http/http.c:3325`).
- **La escritura es bloqueante, desde el hilo del handler:** `http_response_send_vector` hace un
  `sendmsg (MSG_NOSIGNAL)` en loop. Desde la 2.0b-61, un socket lleno espera con `poll (POLLOUT)` hasta la deadline
  de `send_timeout`.
- **La auth custom también bloquea:** corre en `on_headers_complete` (`http/http.c:4182-4189`), antes del body, en el
  hilo de la conexión.
- **Multipart:** se escribe a disco dentro del parser (`O_EXCL`, `http/http.c:2882-2943`). Desde la 2.0b-61, los
  generadores default de nombres llevan una secuencia por petición, que sigue siendo única con keep-alive.
- **Asignaciones por conexión:** en la 2.0b-60, `Connection`, `Socket`, `ConnectionStats` + 2 `PacketsPerType`,
  `CerverReceive` y `file_stats` eran 8 asignaciones por GET. Desde el port de la 1.8 (2.0b-63 y 2.0b-64) las
  conexiones, los sockets y los receives se reciclan con sus stats adentro: GET 1 y POST JSON 19
  (`test/performance.sh`).
- **Lo que ya sirve para el loop:**
  - el parser ya es incremental y push-based (`test/http/receive.c` lo alimenta partido en cada byte);
  - `sendmsg` ya maneja escrituras parciales (`http_response_parts_advance`);
  - el thpool ya tiene cola acotada, `reject` y `drain` (`threads/thpool.c`).
- **El protocolo TCP no comparte nada de esto:** la web no crea `Client` ni usa el poll, `ReceiveHandle` ni los
  `Handler`. Los puntos de corte son `cerver_register_new_connection_normal` (`handler.c:2783`) y `cerver_start_tcp`
  (`cerver.c:2404`). El enum está en `include/cerver/cerver.h:130-141`.
- **Lo que trajeron las ramas viejas (F0):**
  - de `http-optimizations`, llhttp (`src/cerver/http/parser/`), fuera del build hasta F2;
  - de `ws`, solo la historia: su handshake y `http_web_sockets_send_compile_frame` sirven de referencia para F6a
    (`git show ws:src/cerver/http/websockets.c`). Su parser de frames lee un frame por `recv`, sin límites.

### 8.4 Fases

**Cada fase es una beta 2.1b-N** de `nightly` → `nightly-beta`, y cierra con:

1. gcc con `TYPE=development|test|beta|production` y `CC=g++` sin warnings nuevos, sobre `gcc:16.2` /
   `debian:trixie-slim`;
2. el gate de `nightly` en verde (§8.5);
3. los bindings al día cuando la fase cambia la API;
4. la validación con aplicaciones reales fuera del repositorio (§8.6);
5. el commit dedicado «Updated version to Beta 2.1b-N» con su `CHANGELOG.md`;
6. el estado al día en este roadmap.

El orden de las betas no es el de los números de las fases: F2 (llhttp) se adelantó porque casi solo toca el parser y
`src/cerver/http/`, y WebSocket entra en dos partes, primero sobre el modelo de hilos (F6a) y después sobre el loop
(F6b).

| Fase | Beta | Contenido | Prerrequisito |
|---|---|---|---|
| **F0** | 2.1b-7 | Ramas, merges de `ws` y `http-optimizations`, `.gitattributes`, CI por rama en `gcc:16.2`, este roadmap | 2.0b-61 publicada en `http` |
| **F2** | 2.1b-8 | llhttp 9.4.3: modo estricto, todos los métodos HTTP, lenient por cerver | F0 |
| **F6a** | 2.1b-9 | WebSocket completo sobre hilos (RFC 6455 y permessage-deflate), el cliente, y el port de la 2.0b-66 que necesita | F2 |
| **Merge** | 2.1b-10 | Un solo merge local de `http` desde el tag de la 2.0b-70 (trae de la 2.0b-66 a la 70: el port de la 1.8 y de la 1.8.1, la seguridad de JWT y JSON, los objetos calientes), y el diseño de F8 y F9 en este roadmap | 2.0b-70 publicada; 2.1b-9 en `nightly-beta` |
| **F1** | 2.1b-11 | Preparación: la lista de cabeceras y la respuesta estructurada, `Connection: close` por petición, `framed`, el receive fuera de la arena con `http_receive_reset`, el log y los stats por petición | F2 + el merge |
| **Arreglos** | 2.1b-12 | Lo que encontró la revisión de la 2.1b-10, primera parte (§8.4.12): los arreglos de la 2.0b-71 portados a mano, el stream de WebSocket que no empieza, los contadores, la URL y los subprotocolos del cliente, los símbolos internos ocultos, el benchmark de mensajes | F1 |
| **Arreglos** | 2.1b-13 | La segunda parte (§8.4.12): los de la 2.0b-72 portados a mano, el resto de WebSocket (servidor, cliente, deflate), el parser, la cobertura, y la API de WebSocket (structs opacos, stats, `_milliseconds`, las cabeceras del 101) | 2.1b-12 |
| **Estructura** | 2.1b-14 | La estructura por dominios, la documentación con Doxygen y la licencia Apache-2.0, sembradas de `labs` (3.0b-3) | 2.1b-13 |
| **F3** | 2.1b-15 | Event loop, cerrando por petición | F1 |
| **F4** | 2.1b-16 | Keep-alive real | F3 |
| **F5** | 2.1b-17 | Pools nombrados, health / ready, métricas | F4 |
| **Arreglos** | 2.1b-18 | Los arreglos de la auditoría de las otras líneas (§8.4.13): el core de la 1.9b-2 (con el stop por un pipe), el HTTP de la 2.0b-75 y el dueño del stream de WebSocket de la 3.0b-4 | F5 |
| **F4b** | 2.1b-19 | La forma completa del keep-alive: los hilos del pool leen, parsean y contestan la siguiente petición de una conexión conservada (§8.4.4b); con el backlog de rendimiento y de tests | 2.1b-18 |
| **Sincronización** | 2.1b-20 | El port del Release 1.9 de `core` y de la 2.0b-77 de `http` | 2.1b-19 |
| **F6b** | 2.1b-21 | WebSocket sobre el loop, la cola acotada y el backpressure (A5), y el resto del backlog §31.2 de WebSocket y del parser | F4, F6a |
| **F8a** | 2.1b-22 | TLS sobre hilos y en los clientes (todos los cervers TCP) | F1 |
| **F8b** | 2.1b-23 | TLS no bloqueante en el loop, y los arreglos de la validación de la 2.1b-22 | F4, F8a |
| **F7** | 2.1b-24 | Auth asíncrona | F5 |
| **Sincronización** | 2.1b-25 | El port del Release 1.9.1 de `core` y de la 2.0b-78 de `http`, y el backlog de TLS, de la auth remota y del parser | F7 |
| **F9a** | 2.1b-26 | HTTP/2 sobre hilos, el servidor: h2c y h2, HPACK, las defensas, y la cancelación del handler | F8a |
| **Sincronización** | 2.1b-27 | El port del core de la 1.9.2, la 1.9.3 y la 1.9.4 de `core` (el que la 2.0b-81 lleva, con lo del core de la 3.0b-14 de `labs`) | 2.1b-26 |
| **F9a** | 2.1b-28 | HTTP/2 sobre hilos, la segunda parte: WebSocket sobre h2 y el cliente HTTP | 2.1b-27 |
| **Arreglos** | 2.1b-29 | Los avisos de lo obsoleto (§8.4.10) y lo de la 2.0b-82 que no es multipart | 2.1b-28 |
| **Sincronización** | 2.1b-30 | El port del Release 1.9.6 de `core` y de la 2.0b-83 de `http`, y el TLS de cada listener, la redirección a https y HSTS (§8.4.8.13) | 2.1b-29 |
| **F9b** | 2.1b-31 a 2.1b-33 | HTTP/2 en el loop | F8b, F9a |
| **Merge a `http`** | → 2.1 | Lo terminado, como mínimo F0–F5 (§8.4.11) | 2.0 en `master` |

- **La 2.1b-14 fue la estructura,** así que F3 y las fases que siguen se recorren una beta; **la 2.1b-18 (los arreglos
  de las otras líneas) y la 2.1b-19 (la forma completa del keep-alive)** recorren F6b y las fases que siguen dos
  betas más.
- **F7 va antes de F9** (el usuario, 2026-11-17): la auth asíncrona es la 2.1b-24.
- **F9a se parte en dos betas después de una de sincronización** (el usuario, 2026-11-23): la 2.1b-25 trae lo que
  `core` y `http` arreglaron desde la 2.1b-24 y el backlog; el servidor de HTTP/2 es la 2.1b-26, WebSocket sobre h2 y
  el cliente HTTP la 2.1b-27, y F9b pasa a la 2.1b-29.
- **Otra sincronización antes de la segunda parte de F9a** (el usuario, 2026-12-02): la 2.1b-27 trae el core de la
  1.9.2 a la 1.9.4, el que la 2.0 lleva; WebSocket sobre h2 y el cliente HTTP pasan a la 2.1b-28, los arreglos a la
  2.1b-29 y F9b a la 2.1b-30.
- **La 2.1b-29 sin el drenado con el deadline ni varias direcciones de escucha** (2026-12-17): el drenado deja a la
  vista un defecto del loop que no cabe en una beta de arreglos (como en `labs`), y las direcciones de escucha son del
  core compartido, así que van primero a `core` como una 1.9.x. Lleva lo de la 2.0b-82 que no es multipart.
- **Una sincronización antes de F9b** (2026-12-21): la 2.1b-30 trae los listeners de la 1.9.6, que en esta línea piden que
  cada uno decida su TLS; F9b pasa a la 2.1b-31 y se parte en tres.
- **`nightly` ya no mergea `http`** (desde la 2.1b-15): el código de las dos líneas ya es otro (llhttp, la lista de
  cabeceras, la estructura por dominios, el loop), y un merge solo trae conflictos. Los arreglos de `http` se portan
  a mano, archivo por archivo, como en la 2.1b-12 y la 2.1b-13 (§8.4.12) y como hace `labs`. El `.gitattributes` con
  `merge=ours` de F0 ya no se usa.
- **El orden pone el loop primero:** F1–F5 es lo que necesitan las aplicaciones (saturación, keep-alive, pools) y el
  mínimo para integrar a `http`. F8a y F9a podrían ir antes del loop (no lo necesitan), pero se hacen después para no
  escribir dos veces la integración con la recepción de THREADS que F1 reorganiza.

#### 8.4.0 F0 — La línea (2.1b-7)

**Antes, en la línea estable (`http`, 2.0b-61):** los tres arreglos que no necesitan el loop, con su test: el 500
cuando el handler no responde, `poll (POLLOUT)` en `EAGAIN` con la deadline de `send_timeout`, y la secuencia por
petición en los nombres default de uploads.

**F0 en `nightly`:**

1. **La rama:** `nightly` nace de `http` en la 2.0b-61.
2. **El merge de `ws`** (la línea 2.1b-1…6 de 2020), con `-s ours`: registra su historia sin traer contenido. Su
   código no compila con la API actual y su contenido entraría en silencio (el `HttpCerver` cambiaría de ABI). Se
   mergea la punta de `ws-beta` (`707e4133`, 2.1b-6), que contiene a `ws` y a los merges de las betas 2.1b-5 y 2.1b-6.
3. **llhttp:**
   - un commit siembra los seis archivos de `http-optimizations` (`src/cerver/http/parser/{llhttp,api,http}.c` y
     `include/cerver/http/parser/{llhttp,api,helpers}.h`);
   - el `makefile` los deja fuera de `SOURCES` (`LLHTTPDIR`) hasta F2;
   - después, el merge de `http-optimizations` con `-s ours`. Así no entran el borrado de `http_parser.h`, el
     `-Wpedantic` comentado ni el test y el benchmark del parser nuevo.
4. **`.gitattributes` con `merge=ours`,** solo en `nightly`, para `version.txt`, `include/cerver/version.h`,
   `Dockerfile`, `cerver-install.sh`, `CHANGELOG.md` y `roadmap.md`. Necesita `git config merge.ours.driver true` en
   cada clon (`CLAUDE.md`).
5. **El CI:** los jobs que compilan en el runner corren en `container: gcc:16.2`; los sanitizers corren en un
   `docker run` de esa imagen (TSan necesita el `sysctl` del host). La integración y el fuzz ya corren en
   `Dockerfile.test` y `Dockerfile.fuzz`, sobre `gcc:16.2` desde la 2.0b-61.
6. **Los workflows por rama** (§8.7): `scheduled.yml`, los nombres y las imágenes de cada beta, la imagen `nightly`.
7. **Este roadmap** reemplaza al de `http` en `nightly`.
8. **«Updated version to Beta 2.1b-7»,** que continúa los tags `2.1b-1…6` de `ws`.
9. **`nightly-beta`** nace de la 2.0b-61 de `http-beta`, y el PR `nightly` → `nightly-beta` crea `2.1b-7`
   («Nightly Beta 2.1b-7»).
10. **Sin tags `archive/*`:** `2.1b-6` marca la punta de `ws`, y `ws`, `ws-beta` y `http-optimizations` quedan como
    ancestros de `nightly`. Esas ramas ya no reciben trabajo.

#### 8.4.1 F1 — Preparación (2.1b-11)

No cambia el modelo en THREADS (una petición por conexión, cerrada después de su respuesta). Separa lo que es «por
conexión» de lo que es «por petición» y deja la respuesta descrita sin su protocolo. **Implementada.**

**La lista de cabeceras** (`http/headers.{h,c}`, `HttpHeaders`):

- las cabeceras en el orden en que se agregaron; un nombre se puede repetir (`Set-Cookie`) y puede ser cualquier token,
  no solo uno de los 63 tipos (un nombre conocido se guarda con su tipo, sin distinguir mayúsculas);
- cada campo queda escrito como su línea `Nombre: valor\r\n` en un búfer: HTTP/1.1 lo envía tal cual, y un protocolo
  que codifica sus cabeceras (HPACK) tiene el nombre y el valor de cada una sin volver a parsear;
- 32 campos y 512 bytes dentro de la lista, y memoria propia hasta 256 campos y 16 KiB;
- un valor con CR, LF o NUL y un nombre que no es token se rechazan (antes no se revisaban), y nada se corta a 256
  bytes.

**La respuesta estructurada** (`http/response.{h,c}`):

- `HttpResponse` es su status y su lista de cabeceras; `header` / `res` son la caché de su forma en HTTP/1.1, que se
  descarta cuando cambia una cabecera o el status;
- **un solo serializador**, `http_response_compile_header ()`: la línea de status, `Server`, las cabeceras de la
  respuesta, las del cerver que la respuesta no tenga (`http_cerver_add_responses_header ()`) y la línea vacía. Los
  cinco formatos escritos a mano (el header simple, el de JSON, el de varias cabeceras, el 304 y los de
  `render_text` / `render_json`) desaparecieron;
- la API: `http_response_header_set / _add / _remove / _count / _get` por tipo y sus variantes `_by_name`; las
  funciones anteriores (`http_response_add_header ()` y las demás) se conservan con su semántica (reemplazar la de su
  tipo);
- **el mensaje** que se envía (`HttpResponseMessage`) lleva el status, las cabeceras de la respuesta y las que cerver
  agrega para la petición como otra lista, en la pila: HTTP/1.1 envía el header compilado, las líneas agregadas, la
  línea vacía y el body en un `sendmsg`, sin asignaciones (GET 0, POST JSON 14);
- **`Connection: close` salió de lo compilado:** se agrega con las cabeceras de la petición cuando la conexión se va a
  cerrar (en THREADS, siempre) y la respuesta no trae su propia `Connection`. El 503 estático lo conserva; el 101 y el
  `100 Continue` no lo llevan;
- **lo que le queda a HTTP/2 (F9a):** desde la 2.1b-13 el gzip y el 304 filtran la lista de cabeceras
  (`HttpResponseFilter`: quitan `Content-Length`, dejan solo las que un 304 conserva), pero el mensaje todavía lleva
  el header de HTTP/1.1 ya compilado y el 304 rearma su línea de status desde esos bytes; sobre h2 el mensaje se
  serializa desde el status y las listas. Un header puesto como bytes (`http_response_set_header ()`) solo existe en
  HTTP/1.1.

**`HttpReceive.framed`:** la respuesta enviada tiene un final que el cliente encuentra sin el cierre de la conexión:
lleva `Content-Length`, su status no tiene body (1xx, 204, 304), contesta un HEAD, es un stream chunked que envió su
último chunk, o un archivo que se envió completo. No lo tienen un stream a un cliente HTTP/1.0, un body sin su
longitud, un header que cerver no puede completar, el 101 ni una respuesta cuyo envío falló. En F1 nadie decide con
él; es la condición de F4 (§8.4.4).

**La recepción por petición** (`http/http.{h,c}`, `handler.{h,c}`):

- **el receive ya no vive en la arena de su petición:** su dueño le da la memoria y le presta los recursos
  (`HttpReceiveResources`: la arena y los búferes de tokens) con `http_receive_prepare ()`. En THREADS el dueño es el
  hilo (`HandlerThreadContext.http_receive`, 0 asignaciones por conexión); en F3 será la conexión del loop.
  `http_receive_create ()` sigue creando un receive con su propia memoria;
- **`http_receive_reset ()`:** termina la petición (sus uploads, el lugar de su upgrade, el request con sus deleters,
  el parser de sus partes), libera la arena, reinicia el parser (`llhttp_reset ()` y los callbacks que una petición
  cambió) y todos los campos de una petición, y crea el request siguiente. Conserva lo de la conexión: su cerver, los
  recursos, `keep_alive`, `upgraded` y el estado del cliente. En F1 nadie la llama en producción: la usa F4;
- **por petición, dentro del receive:** el reloj (`start_time`), los bytes recibidos, los diagnósticos de `recv ()` y
  las deadlines de cabeceras y de petición. El timeout de inactividad y el `SO_RCVTIMEO` aplicado son de la conexión;
- **el log y los contadores** de una petición que termina están en `http/access.{h,c}` (`http_access_request ()`), y
  `cerver_receive_http ()` es el ciclo de la conexión: prepara el receive, recibe, cierra la petición, entrega la
  conexión a su WebSocket o la suelta.

**Lo que una petición todavía asigna** (medido con valgrind, en régimen): nada en un GET, un JSON, un stream, un
archivo, un POST de texto o un 404; 15 asignaciones con dos parámetros de query (la lista y sus pares) y 45 en un
multipart con un campo y un archivo. Pasarlos a la arena cambia la API de `http_request_get_query_params ()` y de las
partes: queda fuera de F1.

**La validación:** `test/http/headers.c` (la lista), `test/http/responses.c` (la API, los envoltorios, los defaults, la
caché), `test/http/features.c` (`Connection: close` exactamente una vez en cada tipo de respuesta, dos `Set-Cookie`
en el cable y en orden), `test/http/receive.c` (`framed` por tipo de respuesta; muchas peticiones por un mismo
receive con reset, con arena y sin ella, la segunda cortada en cada byte; el cierre de petición por cada estado; un
preflight con cabeceras más largas que las que cabían en una respuesta) y el fuzzer `pipeline` (varias peticiones por
conexión con reset).

#### 8.4.2 F2 — llhttp (2.1b-8)

**El goal:** cambiar http_parser 2.x (Joyent, sin mantenimiento) por **llhttp 9.4.3**, el parser de Node.js, en modo
estricto, con todos los métodos HTTP que reconoce. La pausa por petición y la posición de los bytes sin parsear son lo
que usan F3 (auth y dispatch desde el loop) y F4 (pipelining). Se adelantó a F1 porque casi solo toca el parser y
`src/cerver/http/`; corre sobre el handler de hoy (thpool).

**Las decisiones:**

| Tema | Decisión |
|---|---|
| Versión | llhttp **v9.4.3** (`release/v9.4.3`, 2026-07-30), la última estable al implementar. Reemplaza los sembrados de 6.0.6 de F0 |
| Integración | Un split de cerver en `include/cerver/http/parser/{llhttp,helpers,api}.h` y `src/cerver/http/parser/{llhttp,api,http}.c`, con el estilo de cerver. `llhttp_t` va **embebido** en `HttpReceive` (sin `malloc` / `arena_alloc` del parser) |
| Licencia | llhttp es MIT: cada archivo conserva el aviso de copyright y de permiso, y `thirdparty.md` lista el código de terceros |
| Restyle | `llhttp.c` es generado por llparse (~10 mil líneas): lo reformatea un script verificado fuera del repo (idempotente y el mismo `objdump -d` del `.o` sin `-g` antes y después). Los headers, los renombres y el diseño se hacen a mano; las tablas `XX(...)` no se tocan |
| Choques de nombres | El `llhttp.h` de upstream define `HTTP_METHOD_MAP`, `HTTP_STATUS_MAP` y `HTTP_STATUS_*`, que chocan con cerver. En el split, `method.h` es la única fuente de los métodos; `HTTP_STATUS_MAP` / `llhttp_status` salen (cerver solo parsea peticiones); los mapas que el generado necesita llevan el prefijo `LLHTTP_` |
| Métodos | **Una sola tabla:** `method.h` guarda `REQUEST_METHOD_MAP` con los números de llhttp, los 34 métodos HTTP (0–33) y `QUERY` (46), todos registrables. Se quitan `enum http_method`, `HTTP_METHOD_*`, `HTTP_METHOD_NONE` y `http_method_str ()`: queda `http_request_method_str ()`. `REQUEST_METHOD_SIZE` = 47, `REQUEST_METHOD_UNDEFINED` = 255 (34 es `PRI` en llhttp) |
| Respuestas por método | RTSP y `PRI` (el preface de HTTP/2) los rechaza el parser: 400. Un método que el parser acepta y cerver no mapea: 501 (RFC 9110 §9.1). Uno válido que la ruta no registra: 405 |
| Tokens | Los callbacks `*_complete` de llhttp 9 (`on_url_complete`, `on_header_field_complete`, `on_header_value_complete`) cierran cada pieza; se quita la máquina `HTTP_RECEIVE_TOKEN_*` |
| Estricto | Default estricto: LF sin CR, espacio antes de `:`, `Transfer-Encoding` con `Content-Length`, chunk extensions inválidas y versiones inválidas → 400 |
| Lenient | `HttpParserLenient`, un flag por cada lenient de llhttp 9.4.3 salvo `HEADER_VALUE_RELAXED` (abajo), y `http_cerver_set_parser_lenient ()` por cerver, default 0, con un warning por cada flag que se activa |
| Límites | `max_header_size` y `max_url_size` **siempre activos:** 0 vuelve al default (ya no desactiva el límite). Con http_parser, el 0 seguía topado por sus 80 KiB internos; llhttp no tiene ese tope |
| Etapas | Las de la 2.0b-65 no cambian: `REQUEST_LINE` con el primer byte, `HEADERS` con el primer byte de un field, `BODY` con `on_headers_complete`, `HANDLER` con `on_message_complete`. `test/http/disconnect.c` es el oráculo |
| WebSocket | Fuera de F2: una ruta WebSocket y un `Upgrade` siguen respondiendo 501 hasta F6a |

**Lo que cambia en `http.c`:**

- `on_url`, `on_header_field` y `on_header_value` solo acumulan y cuentan los límites 414 y 431; la url se cierra en
  `on_url_complete` y cada cabecera en `on_header_value_complete`. Un rechazo devuelve `HPE_USER`.
- `on_headers_complete`: el método, el content length con `F_CONTENT_LENGTH` (en llhttp vale 0 sin la cabecera, ya no
  `(uint64_t) -1`; también en la reserva del body), `F_CHUNKED`, el rechazo temprano (413), la auth antes del body y
  `Expect: 100-continue`.
- `on_message_complete` **devuelve `HPE_PAUSED`** (llhttp no permite llamar a `llhttp_pause` desde un callback). Un
  CONNECT o un `Upgrade` llegan aquí antes que `HPE_PAUSED_UPGRADE`, que también es una pausa.
- `llhttp_execute` devuelve el errno: los bytes parseados son `llhttp_get_error_pos ()` menos el buffer. En la pausa se
  guardan cuántos bytes del último buffer quedaron sin parsear (`HttpReceive.unparsed`, una petición en pipeline) y
  `llhttp_should_keep_alive ()` (`HttpReceive.keep_alive_requested`), sin cambiar el cierre: los usa F4.
- Un método que llhttp acepta y cerver no conoce responde 501 desde `on_headers_complete`. Con la tabla única no
  queda ninguno (llhttp en modo petición solo acepta los 35 de la tabla); es una defensa para una versión futura.
- El log de un error usa `llhttp_errno_name ()` y `llhttp_get_error_reason ()`.

**Las diferencias con http_parser,** caso por caso. Se midieron con los dos parsers sobre las mismas peticiones
(36 casos; los iguales no se listan: header sin espacio después de `:`, nombre de header inválido, NUL o un carácter
de control en un valor, `Content-Length` repetido o con signo, versiones 0.9 y 2.0, chunk extension válida, trailers,
dos espacios en la línea, espacio en la url, método en minúsculas, PROPFIND, CONNECT, `Upgrade`, datos después de
`Connection: close`, HTTP/1.0). `test/http/receive.c` prueba cada fila con la respuesta de cerver:

| Caso | http_parser 2.x | llhttp 9.4.3 estricto | Con lenient |
|---|---|---|---|
| Líneas que terminan con LF sin CR | Aceptada | 400 (`HPE_INVALID_VERSION`, «Expected CRLF after version») | `OPTIONAL_CR_BEFORE_LF` **y** `OPTIONAL_LF_AFTER_CR` (uno solo no basta) |
| CR sin LF | 400 (`HPE_LF_EXPECTED`) | 400 (`HPE_STRICT`) | 400 |
| Espacio antes de `:` | 400 | 400 | 400 con cualquier flag |
| Obsolete line folding (un valor que sigue en la línea siguiente) | Aceptada | 400 (`HPE_INVALID_HEADER_TOKEN`) | `HEADERS` |
| `Transfer-Encoding` con `Content-Length` | 400 (`HPE_UNEXPECTED_CONTENT_LENGTH`) | 400 (`HPE_INVALID_CONTENT_LENGTH`) | `CHUNKED_LENGTH` |
| `Transfer-Encoding` sin chunked al final (`gzip`, `chunked, gzip`) | 400 | 400 (`HPE_INVALID_TRANSFER_ENCODING`) | `TRANSFER_ENCODING`: el body se lee hasta el EOF, así que la petición nunca se completa |
| Versión HTTP/1.5 | Aceptada | 400 (`HPE_INVALID_VERSION`) | `VERSION` |
| Espacios después del tamaño de un chunk | Aceptada | 400 (`HPE_INVALID_CHUNK_SIZE`) | `SPACES_AFTER_CHUNK_SIZE` |
| Un chunk sin CRLF después de sus datos | 400 (`HPE_STRICT`) | 400 (`HPE_STRICT`) | `OPTIONAL_CRLF_AFTER_CHUNK` |
| Chunk extension con comillas sin cerrar | Aceptada | 400 (`HPE_STRICT`) | 400 con cualquier flag |
| Un carácter de control en un valor | 400 | 400 | `HEADERS` |
| `QUERY` | 400 (`HPE_INVALID_METHOD`) | Aceptada | — |
| Un método RTSP (`DESCRIBE`) | 400 (`HPE_INVALID_METHOD`) | 400 (`HPE_INVALID_CONSTANT`, «Invalid method for HTTP/x.x request») | 400 |
| El preface de HTTP/2 (`PRI * HTTP/2.0`) | 400 (`HPE_INVALID_METHOD`) | `HPE_PAUSED_H2_UPGRADE` → 400 de cerver | 400 |
| Cabeceras de más de 80 KiB | 400 (`HPE_HEADER_OVERFLOW`) | Aceptada por el parser → 431 por el límite de cerver (64 KiB, siempre activo) | — |

**El lenient que cerver no expone:** el flag `HEADER_VALUE_RELAXED` (0x400) de llhttp 9.4.3 deja a `llhttp_execute ()`
en un bucle infinito con un NUL en el valor de un header (reproducido con los archivos de upstream sin cambios, en
arm64 y amd64, con `-O2` y `-O0`). No está en `HttpParserLenient` ni en la API del split, y
`http_cerver_set_parser_lenient ()` lo descarta. Se revisa en cada versión nueva de llhttp; el fuzzer `lenient`
varía los flags.

**El gate** (además del de §8.5):

- los cortes en cada byte de `test/http/receive.c` y la matriz completa de `test/http/disconnect.c` dan los mismos
  resultados;
- el fuzz pasa con su corpus actual más las semillas nuevas;
- `benchmarks/http-parser.c` queda igual o mejor que http_parser en la misma máquina: http_parser ≈ 1050 MB/s, llhttp
  2233–2497 MB/s (arm64, gcc 16.2, `TYPE=production`);
- `nm -D bin/libcerver.so` sin `http_parser_*` ni `http_method_str`.

#### 8.4.3 F3 — El event loop (2.1b-15)

**Implementado en la 2.1b-15.** `CERVER_HANDLER_TYPE_EVENTS` es opt-in y solo para `CERVER_TYPE_WEB`: los hilos de
I/O aceptan, leen y parsean sin esperar, y el thpool solo corre la auth custom y los handlers. Cada conexión todavía
cierra después de su respuesta (el keep-alive es F4) y THREADS no cambia. El diseño de abajo es el del plan; lo que
la implementación cambió contra él:

1. **La conexión despachada la termina el pool, no el loop.** El hilo que corrió el handler hace el log de acceso, el
   `shutdown (SHUT_WR)`, el drenado y el cierre, igual que THREADS, y devuelve la memoria de la conexión a la lista
   de su loop (con su mutex) sin despertarlo. Por la cola de completados solo regresan el resultado de la auth y los
   jobs que el thpool descartó. Es la palanca principal del rendimiento: el loop no hace ninguna syscall por una
   petición que llegó completa con su conexión. F4 lo cambia a «regresa al loop» cuando la conexión se conserva.
2. **`SO_REUSEPORT` solo con más de un hilo de I/O** (o si la aplicación lo pidió): con un loop dejaría que otro
   proceso se ligara al mismo puerto.
3. **El fd sale del poller antes de cada traspaso** (no `EPOLLONESHOT`: epoll sigue reportando HUP y ERR de un fd sin
   eventos y el loop giraría). El registro es perezoso: el loop lee justo después de `accept4`, y una petición que ya
   llegó nunca entra a epoll.
4. **Una sola ida al pool cuando la auth custom no tiene body que esperar:** el parser solo se pausa en las cabeceras
   si sigue un body; sin body, un único job corre la auth y el handler.
5. **La auth de los static paths** (`realpath`, `stat` y su handler) corre como primer paso del job que sirve el
   archivo, no en el loop.
6. **La sobrecarga se decide al despachar,** con el body ya leído. Con `reject` y el pool lleno (o un drenado que
   rechaza), una petición con body se contesta con 503 al completar sus cabeceras: el body de una petición que no se
   va a atender no se recibe.
7. **El drenado conserva lo de THREADS:** con `run`, una conexión que no ha mandado nada espera su `idle_timeout`
   (acotado por el timeout del drenado) y las que leen terminan con sus timers; con `reject`, 503 a las que ya
   mandaron bytes y cierre a las demás.
8. **Las estacionadas son una FIFO justa:** una petición nueva nunca toma el lugar que el pool acaba de liberar si
   otras ya esperan (bajo carga constante las que esperaban se contestaban mucho después). Un job que sale de la cola
   del pool despierta solo a los loops que esperan en su poller; un loop que corre reparte los lugares al final de
   su paso, y revisa si hay lugar antes de esperar.
9. **WebSocket en EVENTS:** el 101 sale del job del pool y la conexión deja el loop: pasa a su hilo propio de F6a,
   con los bytes que siguieron al upgrade. F6b la regresa al loop.
10. **El poller es una capa interna** (`events/poller.c`: epoll y eventfd, el único backend); kqueue entra con macOS.
11. **Sin fds el loop rechaza todo lo que espera:** con `EMFILE` / `ENFILE` acepta y cierra con el fd de reserva cada
    conexión pendiente, hasta el final de su lote de accepts, y después pausa el accept un tick de la rueda (2^8 ms,
    no los ~17 ms del `nanosleep` de THREADS). Con una conexión por pausa, las demás esperaban segundos en el backlog.

**Los estados** quedaron en seis: `READ` (cabeceras o body, lo dice el receive), `AUTH`, `PARKED`, `DISPATCHED`,
`WRITE` (lo que el loop no pudo escribir de una respuesta corta, con su «siguiente») y `CLOSING` (el linger de un
rechazo). `IDLE` llega con F4.

**Los archivos** (todo interno, en `src/`, `CERVER_HIDDEN`):

- `src/cerver/events/`: `internal.h` (los tipos y prototipos), `poller.c`, `wheel.c` (la rueda de 2^8 slots de
  2^8 ms, con reloj inyectable), `loop.c` (el accept, la cola de completados, las estacionadas, el reciclado),
  `dispatch.c` (el despachador del thpool y el en línea de los tests y del fuzzer), `group.c` (los loops de un
  cerver: arrancar, esperar el stop, el drenado en dos partes);
- `src/cerver/http/core/connection.{h,c}`: `HttpConnection` y su máquina de estados;
- `src/cerver/http/core/handler.c`: las cabeceras partidas en selección y autorización, el despacho y la ejecución
  del parser como funciones que THREADS llama en línea y el loop por etapas (`HttpReceive::connection` es la marca
  de «diferido»); es el primer uso de `llhttp_resume ()`;
- `core/start.c` (el socket no bloqueante, los listen fds de los loops), `core/end.c` (el stop escribe un eventfd;
  el drenado: quiesce de los loops → `thpool_drain ()` → finish de los loops), `handler/internal.h` (el fd de
  reserva), `http/responses/response.c` (el envío sin espera desde el loop).

**La API** (`include/cerver/core/cerver.h`, `@since 2.1b-15`):

```c
CERVER_EXPORT void cerver_set_io_threads (Cerver *cerver, unsigned int n_threads);            // 1
CERVER_EXPORT void cerver_set_max_connections (Cerver *cerver, unsigned int max_connections); // 2^14
CERVER_EXPORT void cerver_set_overload_wait_timeout (Cerver *cerver, u32 seconds);            // 2^5
```

`cerver_start ()` falla con EVENTS en un cerver que no es web o que no tiene thpool. `decode_data` y los generadores
de uploads corren en el hilo de I/O (un `@warning` en sus setters).

**Los tests:** `CERVER_TEST_HANDLER=threads|events` (`test/handler.h`) elige el modelo de los servidores de los
tests; `test/http/server.c`, `disconnect.c` y `features.c` corren cada test en los dos modelos, `receive.c` alimenta
cada petición también por el loop (partida en cada byte) y prueba las estacionadas con un despachador manual y un
reloj propio; `test/bin/events` (el poller y la rueda); el fuzzer `loop`; los scripts (`run.sh`, `integration.sh`,
nginx, autobahn, `performance.sh`) corren los dos modelos.

**El rendimiento** (los defaults: 1 hilo de I/O y 4 del pool; `test/performance.sh` exige que EVENTS llegue al 90 %
de los req/s de THREADS): GET y POST JSON con 8 y 64 conexiones quedaron entre el 94 % y el 108 %, con las mismas
asignaciones por petición (GET 0, POST JSON 14) y la misma cola de latencias.

##### El diseño del plan

**El prerrequisito.** `http` tiene que recibir el port de la 1.8 completa (hasta la 1.8b-9: protocolo portable,
serializador por esquema, game, el deadline total de envío), que cambia `cerver.c`, `handler.c`, `client.c` y
`connection.c`. Llegó con la 2.0b-66, mergeada a `nightly` en la 2.1b-10 (con la 2.0b-70), así que esos conflictos
ya se resolvieron una sola vez.

**La arquitectura:**

```
             SO_REUSEPORT (1 listen fd por loop)
                       │
   ┌───────────────────▼────────────────────┐        ┌─────────────── pools (F5: nombrados) ─────────┐
   │ loop de I/O (1..N hilos, epoll LT)     │  job   │ "default" (CERVER_POOL_THREADS)               │
   │  accept4 · leer · parsear · timers     ├───────►│  etapa auth · handler · estáticos             │
   │  respuestas cortas de cerver           │        │  el handler escribe al fd (poll en EAGAIN)    │
   │  health / ready (F5) · WebSocket (F6b) │◄───────┤                                               │
   └────────────────────────────────────────┘ done   └───────────────────────────────────────────────┘
          (cola MPSC + eventfd por loop)
```

**Estados de la conexión:**

```
READ_HEADERS ─(auth custom)─► AUTH [pool, sin EPOLLIN] ─ok─► READ_BODY ─► (PARKED) ─► DISPATCHED [pool dueño]
   ▲  └─(400/404/405/408/413/414/431)──────┴─rechazo─► WRITE_LOOP ─┐                    │ el handler regresa
   └──── IDLE (idle timer; pending = pipelining) ◄─────────────────┴── keep-alive ? IDLE : CLOSING ◄┘
```

- **El handler type `EVENTS`:**
  - es una entrada nueva en `CERVER_HANDLER_TYPE_MAP` (`include/cerver/cerver.h:130-141`), solo para
    `CERVER_TYPE_WEB`; con otro tipo de cerver, `cerver_start` falla;
  - `cerver_start_tcp` (`cerver.c:2404`) arranca N loops, `CERVER_IO_THREADS=1` por default.
- **Los loops:**
  - cada uno tiene su `epoll` (level-triggered), su listen fd con `SO_REUSEPORT` y su `eventfd` de despertar;
  - aceptan con `accept4 (SOCK_NONBLOCK | SOCK_CLOEXEC)`, reutilizando el fd de reserva y el backoff de
    `EMFILE` / `ENFILE` y los errores que se ignoran hoy en `handler.c`.
- **El hilo principal** no corre un loop. Espera con `poll` sobre un `eventfd` de stop, con las señales desbloqueadas,
  así que `EINTR` = `cerver_stop_request`, como hoy en `accept`. Así `cerver_start` regresa y el signal handler de la
  aplicación corre sin cambios.
- **La lectura:**
  - `recv` no bloqueante sobre un buffer por loop (2^16);
  - los tokens se acumulan en los buffers de la conexión;
  - lo que sobra tras una pausa va a `pending`.
- **El traspaso al pool:**
  1. el loop deja de vigilar el fd (`EPOLLONESHOT` sin re-armar);
  2. la conexión pasa al pool por la cola del thpool, cuyo mutex hace de barrera de memoria;
  3. el hilo del pool, al terminar, la empuja a la cola de completados del loop dueño y escribe su `eventfd`;
  4. el loop decide (en F3, siempre cierre) y re-arma con `EPOLL_CTL_MOD`.

  **Nunca dos hilos tocan la misma conexión.**
- **La escritura (decisión: el handler escribe).** Mientras el handler corre, la conexión es suya: escribe directo al
  fd no bloqueante, con `poll (POLLOUT)` en `EAGAIN` hasta `send_timeout`. Por eso:
  - «regresa 0 = enviado» sigue siendo cierto;
  - `sendfile`, las respuestas compiladas compartidas, las cabeceras en la pila y `http_response_delete` justo después
    de enviar siguen igual.
- **Lo que escribe el loop:** solo las respuestas cortas de cerver (400, 404, 405, 408, 413, 414, 431, 503,
  100-continue, OPTIONS automático, 308). Son precompiladas, con buffer de salida y `EPOLLOUT` si hay `EAGAIN`. Los
  estáticos (`sendfile`), admin y métricas van al pool.
- **La auth custom en el pool (decisión).** Al completar las cabeceras de una ruta con auth custom:
  1. llhttp se pausa y el loop quita `EPOLLIN`;
  2. un job de auth corre en el pool;
  3. si rechaza, la respuesta sale antes del body y la conexión se cierra (se conserva el rechazo temprano de la
     Fase 1); si acepta, el loop retoma la lectura del body y despacha el handler.

  La auth Bearer JWT es CPU y se queda en el loop. Con `authentication_with_body`, la auth corre como primera etapa del
  job del handler.
- **El backpressure (las políticas de hoy, sin ocupar hilos):**
  - `reject`: con la cola del pool llena, 503 desde el loop;
  - `wait`: la conexión **se estaciona en el loop** (FIFO acotada, estado `PARKED`) hasta que un completado libere
    lugar o venza `wait_timeout`, que responde 503 + `Retry-After`;
  - el accept nunca se bloquea; el límite global es `CERVER_MAX_CONNECTIONS` (2^14).
- **Los timers:** una rueda por loop con ticks de 2^8 ms y una deadline activa por conexión: cabeceras (16 s, 408),
  request total (opcional), idle (F4), escritura del loop y espera estacionada.
- **El apagado:**
  1. stop;
  2. los loops cierran sus listen fds;
  3. las conexiones que leen terminan su petición (con su deadline);
  4. las DISPATCHED responden;
  5. `thpool_drain` con la política y el timeout de hoy;
  6. join de los loops y teardown.
- **Multipart en el loop (decisión).** La escritura a disco se queda en el loop: un proxy delante bufferea los bodies
  y las escrituras van a page cache o tmpfs. Se mide el tiempo de escritura en las métricas; si un percentil supera el
  umbral, pasa al pool en una fase posterior.

**El código central (borrador):**

```c
// include/cerver/events/loop.h
typedef enum HttpConnectionState {
	HTTP_CONNECTION_STATE_READ_HEADERS = 0, HTTP_CONNECTION_STATE_AUTH, HTTP_CONNECTION_STATE_READ_BODY,
	HTTP_CONNECTION_STATE_PARKED, HTTP_CONNECTION_STATE_DISPATCHED, HTTP_CONNECTION_STATE_WRITE_LOOP,
	HTTP_CONNECTION_STATE_IDLE, HTTP_CONNECTION_STATE_CLOSING
} HttpConnectionState;

typedef struct HttpConnection {
	int fd; struct EventLoop *loop; HttpConnectionState state;
	char ip[46]; struct sockaddr_storage address;
	HttpReceive *receive;                 // reutilizado entre peticiones (http_receive_reset)
	struct Arena *arena;                  // por conexión, de un pool del loop; arena_reset por petición
	String *url_buffer, *field_buffer, *value_buffer;
	char *pending; size_t pending_len;    // bytes sin parsear tras la pausa (auth / pipelining)
	char *out; size_t out_len, out_sent;  // respuestas del loop (y frames de WebSocket en F6b)
	unsigned int n_requests; struct HttpPool *pool;
	struct TimerEntry timer; struct HttpConnection *next;   // lista intrusiva (estacionadas / completadas)
} HttpConnection;

typedef struct EventLoop {
	int epoll_fd, wake_fd, listen_fd; pthread_t thread; struct Cerver *cerver;
	char *read_buffer; size_t read_buffer_size;   // uno por loop, no por conexión
	pthread_mutex_t done_mutex; HttpConnection *done_head, *done_tail;
	struct TimerWheel *timers; struct ArenaPool *arenas;
	unsigned int n_connections;
} EventLoop;
```

```c
static void http_connection_readable (EventLoop *loop, HttpConnection *connection) {

	ssize_t rc = 0;
	while ((rc = recv (connection->fd, loop->read_buffer, loop->read_buffer_size, 0)) > 0) {
		http_receive_handle (connection->receive, rc, loop->read_buffer);
		if ((connection->state != HTTP_CONNECTION_STATE_READ_HEADERS)
			&& (connection->state != HTTP_CONNECTION_STATE_READ_BODY)) break;    // pausado: auth, dispatch o error
	}

	if (rc == 0) http_connection_close (loop, connection, false);
	else if ((rc < 0) && (errno != EAGAIN) && (errno != EINTR)) http_connection_close (loop, connection, true);

}
```

**Los archivos:**

- Nuevos: `src/cerver/events/{loop,timers,dispatch}.c`, `src/cerver/http/connection.c` y sus headers espejo.
- Cambian:
  - `cerver.h`, y `cerver.c` (start, stop, teardown);
  - `http/http.c` (las pausas, la entrada, la auth y el dispatch);
  - `http/response.c`, `http/stream.c`, `handler.c`.

**La API:**

```c
CERVER_EXPORT void cerver_set_io_threads (Cerver *cerver, unsigned int n_threads);            // 1
CERVER_EXPORT void cerver_set_max_connections (Cerver *cerver, unsigned int max);              // 2^14
```

#### 8.4.4 F4 — Keep-alive real (2.1b-16)

**Implementado en la 2.1b-16.** Una conexión atiende más de una petición: por default con
`CERVER_HANDLER_TYPE_EVENTS`, y solo si se pide (`http_cerver_set_keep_alive ()`) con los demás handler types. El
diseño de abajo es el del plan; lo que la implementación cambió contra él:

1. **La decisión va en dos pasos.** `http_receive_keep_alive_decide ()` corre al completar la petición, antes de
   atenderla: deja `HttpReceive::keep_alive` (ahora un valor de cada petición) y así la respuesta lleva su
   `Connection`. `http_receive_keeps_connection ()` la confirma después de la respuesta: contestada, delimitada,
   sin falla de envío, atendida (también un 404 de cerver), sin upgrade, con el cliente conectado y sin stop. Una
   respuesta con su propio `Connection: close` cierra.
2. **El stop se lee de `stop_requested`** (`cerver_is_stopping ()`, oculto), no de `cerver_is_running ()`, que es
   falso en un cerver que no ha arrancado.
3. **La conexión conservada regresa a su loop sin despertarlo.** El hilo del pool que contestó hace el log y
   `http_receive_reset ()` (los deleters de la aplicación nunca corren en el hilo de I/O), agrega la conexión a las
   ociosas de su loop y arma su socket él mismo (`event_loop_idle_enter ()`, con el mutex de esa lista); el loop la
   encuentra cuando su cliente manda la siguiente petición y la reclama con el mismo mutex
   (`event_loop_idle_claim ()`). El socket de una ociosa se reporta una sola vez (`EVENT_INTEREST_ONCE`,
   `EPOLLONESHOT`): queda registrado y silencioso, así el traspaso al pool no cuesta una syscall. Por la cola de
   completados solo regresa la que trae bytes detrás (una petición en pipeline) o la de un loop que se detiene.
   La primera versión regresaba todas por la cola con su eventfd; esta casi duplicó los req/s con keep-alive.
4. **El camino del cierre no cambió:** una conexión que no se conserva la termina el hilo del pool, como en F3.
5. **Las ociosas no tienen timer propio:** el loop las revisa cada `EVENT_LOOP_IDLE_SWEEP` (2^8 ms) mientras
   tenga alguna, y solo la primera ociosa lo despierta. Vencen en orden (todas esperan lo mismo).
6. **El tope de conexiones:** el loop acepta la conexión nueva y entonces cierra su ociosa más antigua; solo sin
   ociosas pausa el accept. Las conexiones reportadas se atienden antes de aceptar.
7. **El cierre de una ociosa** (su tiempo, un stop) es `shutdown (SHUT_WR)` y esperar el cierre del cliente, sin
   reset; la que cede su lugar en el tope se cierra de inmediato. Una conexión que termina entre dos peticiones no
   se registra ni se cuenta como petición (`EventLoop::n_idle_closed`).
8. **Las peticiones en pipeline** se atienden una a la vez; la que sigue a una que el loop contestó solo espera al
   siguiente paso del loop, sin recursión.
9. **THREADS, opt-in:** el hilo se queda con la conexión entre peticiones (`cerver_receive_http_idle ()`, `poll ()`
   en tramos de 2^6 ms). Una conexión solo se conserva si ninguna otra espera un hilo en la cola del pool: bajo
   carga degrada a cerrar por petición, avisando con `Connection: close`. Una ociosa **nunca se cierra** para la
   que espera (la primera versión lo hacía: detrás de nginx, que reusaba esa conexión en ese instante, eran 502,
   24 de 7,680 con la máquina cargada): su hilo la regresa a la cola del thpool tal como está, con sus peticiones
   y su deadline (`CerverReceive::n_requests`, `idle_deadline`; `cerver_receive_http_yield ()`), y toma la que
   espera; el hilo que la saca sigue esperando su siguiente petición. Antes de cederla espera un tramo corto
   (2^2 ms), así los hilos se turnan las ociosas sin girar. Como la ociosa encolada cuenta como una que espera,
   un cerver con hilos conserva una conexión ociosa por hilo y cierra las demás al contestarlas.
10. **nginx en los tests** ya tenía `proxy_http_version 1.1`; cambió `keepalive_requests` a 512 (menos que cerver),
    `test/nginx/run.sh` mide el reuso con `cerver_http_reused_connections_total`, corre también THREADS con
    keep-alive (`keep`) y la configuración `restart`: dos cervers que se reinician bajo carga, sin ninguna falla.
11. **Un rechazo siempre anuncia su cierre.** `http_receive_reject ()` deja el status de la petición antes de
    enviar, y una respuesta a una petición que no quedó `COMPLETED` ni `UNHANDLED` lleva `Connection: close`
    aunque `keep_alive` esté encendido (`http_receive_was_handled ()`, la misma condición con la que
    `http_receive_keeps_connection ()` cierra después). Faltaba en un caso: con EVENTS una petición sin body se
    autoriza junto con su handler, cuando el cerver ya había decidido conservar la conexión; su 401 salía sin
    `Connection: close` y la conexión se cerraba después (detrás de un proxy, un 502 en la siguiente petición que
    la reusa). Lo encontró un mutante que sobrevivió; `test_keepalive_rejected` lo cubre y falla contra el código
    anterior. `keep_alive` no se toca en el rechazo: quien lo sostiene a mano lo conserva.
12. **El rendimiento medido: alrededor del 150 %, no claramente más** (2.1b-16, con el servidor de benchmarks
    de 4 hilos y 1 hilo de I/O y `benchmarks/load` en el mismo contenedor). En unas veinte medianas los cuatro
    casos de `test/performance.sh` (GET y POST JSON con 8 y 64 conexiones) van del 135 % al 176 %, y con cargas
    cuatro veces más largas y 7 corridas quedan en 147 %, 146 %, 144 % y 148 %: **el mínimo del 150 % falla más o
    menos en la mitad de las corridas.** No es ruido ni un candado (se probó un hilo del pool que busca su
    siguiente trabajo antes de dormirse, y un loop que no duerme por el mutex de sus ociosas: ninguno movió las
    medianas). Es la forma del camino: una petición de una conexión conservada todavía cruza tres hilos (el
    cliente, el loop que la lee y el hilo del pool que la contesta) y despertar a cada uno cuesta ~8–10 µs en esa
    máquina; con 8 conexiones tarda ~44 µs contra ~63 µs de una con su propia conexión. Con 64 conexiones el
    límite es el hilo de I/O (2 hilos de I/O suben los dos modos juntos: 188 k y 278 k req/s). El techo sin esos
    cruces lo da THREADS con keep-alive, donde el mismo hilo lee y contesta: 440–590 k req/s contra 110–155 k.
    **La decisión (2026-11-15):** el mínimo del 150 % no se baja, y la forma completa (el loop entrega al pool
    una conexión ociosa que se puede leer, el pool la lee, la parsea y la contesta, y la devuelve cuando la
    petición no está completa, necesita su autenticación o es de otro pool) es su propia beta, **la 2.1b-19 (F4b)**.
13. **El hilo que sigue a su conexión** (implementado en la 2.1b-17, **apagado por default**:
    `http_cerver_set_keep_alive_follow (microsegundos)`, `HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT` = 2^6). El hilo del
    pool que contestó una petición de una conexión conservada busca la siguiente en su socket durante ese tiempo,
    sin dormir (`recv` sin bloqueo), y si llega la parsea y la atiende él mismo: esa petición no pasa por el loop
    ni despierta a otro hilo (`http_connection_work_follow ()` en `http/core/connection.c`).
    - **Solo cuando ningún trabajo espera por un hilo de su pool** (`EventDispatcher::is_awaited`, que con el
      thpool es `thpool_has_queued ()`, un valor atómico), y deja de buscar en cuanto llega uno (sin contarlo
      como fallo) o el loop empieza a detenerse: el tiempo que un hilo busca es tiempo que no le da a una
      petición que ya está ahí.
    - **Un cliente que no manda a tiempo se busca menos:** cada fallo seguido dobla las peticiones que no se
      siguen (1, 3, 7 … 63) y una que llega a tiempo lo reinicia (`HttpConnection::follow_misses`,
      `follow_skip`).
    - **Lo que el hilo no atiende regresa al loop tal como quedó**, con tres outcomes nuevos: `READING` (la
      petición no está completa en lo que leyó: el loop lee el resto, con sus deadlines desde ese momento),
      `PAUSED` (necesita otro trabajo: su auth antes del body, es de otro pool, el loop rechaza peticiones o hay
      estacionadas esperando lugar en ese pool, que van primero) y `FAILED` (no se pudo parsear o se rechazó, el
      hilo ya la contestó: el loop cierra con linger).
    - **Lo medido** (el servidor de benchmarks con 4 hilos, con y sin él en la misma corrida y con las cargas de
      otra sesión en la máquina; las cifras de esa máquina se mueven ±10 % entre corridas): con 4 conexiones,
      78 k → 137 k req/s (de 152 % a 267 % de una conexión por petición); con 8, 133 k → 128 k (sin cambio: la
      mitad del tiempo hay trabajos esperando); con 16, 226 k → 192 k; con 32, 251 k → 236 k; con 64, 253 k → 239 k.
      Con más conexiones que hilos casi ninguna petición se sigue y el resultado queda igual o algo por debajo
      (−5 % a −15 %), porque el generador de carga comparte los procesadores con los hilos que buscan. Con la
      máquina más quieta, y antes de la regla de no seguir con trabajos esperando, 4 conexiones dieron 102 k →
      255 k y 8 conexiones 182 k → 299 k. **Por eso queda apagado por default**: gana cuando el cerver tiene hilos
      y procesadores libres y los clientes mandan enseguida. El caso de 64 conexiones no cambia: su límite es el
      loop.
    - `cerver_http_followed_requests_total` y `connections.n_followed` en las stats de admin las cuentan.
    - En el tope de conexiones, una conexión que su hilo sigue todavía no es ociosa: el accept solo cierra
      ociosas (o se pausa un tick si no hay).
    - **Lo que falta para pasar del 150 % con muchas conexiones:** sacar la lectura y el parseo del loop (que el
      loop le dé al pool la conexión ociosa que se puede leer). No está hecho.
14. **El margen de las asignaciones de `test/performance.sh`** (2.1b-17): el chequeo de 0 asignaciones por
    petición de GET con event loops y una conexión por petición falló en el gate con 33 asignaciones en 1024
    peticiones (el margen eran 24: 3 por cada una de las 8 conexiones de la carga). El árbol de asignaciones de
    valgrind las nombra: **no son de las peticiones, son conexiones que el loop crea tarde.** El loop acepta una
    conexión mientras las anteriores todavía las cierra un hilo del pool y no han regresado a su lista de
    recicladas, así que crea un objeto más, y cada uno son 11 asignaciones (`connection_new ()`, su socket, las 6
    de `http_connection_new ()` y el primer crecimiento de sus tres búferes de texto). Después de la carga de
    calentamiento el loop tenía 11 objetos para 8 conexiones, y durante la medición creó entre 0 y 3 más según la
    corrida (la 2.1b-16 dio 0 en sus tres corridas, el árbol de la 2.1b-17 da 11 o 33). Los objetos se reciclan:
    su número lo acota la concurrencia. `ALLOCATIONS_PER_CONNECTION` pasa de 3 a 11, lo que cuesta una conexión
    nueva; una asignación por petición seguiría siendo 1024 contra un margen de 88.

**La API** (`include/cerver/http/core/limits.h`, `@since 2.1b-16`): `http_cerver_set_keep_alive ()`,
`http_cerver_set_keep_alive_timeout ()` y `_milliseconds` (2^7 s), `http_cerver_set_keep_alive_requests ()` (2^10).

**Los tests:** `test/http/keepalive.c` (un cerver real en los dos modelos: N peticiones, pipelining, HTTP/1.0, el
close del cliente, el máximo, el idle, sin delimitar, sin respuesta, el estado entre peticiones, los rechazos, el
drenado, el tope, THREADS bajo presión); la región `kept` de `test/http/receive.c` (el loop con el despachador
manual y el reloj propio); el fuzzer `loop` con varias peticiones por conexión; `test/performance.sh` exige que
las conexiones conservadas den al menos el 150 % de los req/s de una conexión por petición, con las mismas
asignaciones (GET 0, POST JSON 14): **ese mínimo no se cumple de forma estable** (punto 12). El hilo que sigue a
su conexión (punto 13, 2.1b-17) tiene sus tests en la región `kept` de `receive.c` (la atiende el hilo, llega
incompleta, necesita otro trabajo, no se puede parsear, un trabajo espera, una estacionada va primero, el loop
rechaza), en `keepalive.c` (las que el loop no leyó, el stop y la petición que espera) y en `pools.c` (solo las
de su pool).

##### El diseño del plan

**`http_receive_reset ()`, entre peticiones de una conexión** (existe desde F1, §8.4.1; F4 es quien la llama):

- reinicia `receive_status`, `type`, `dispatch`, `node`, `endpoint`, `route`, `served_file`, `head`,
  `max_body_size`, `status`, `sent`, `is_multi_part`, `header_size`, `n_headers`, `body_size`, `n_parts`,
  `responded`, `framed`, `stream`, `stage`, el reloj, los bytes recibidos, los diagnósticos y las deadlines;
- `settings.on_body` vuelve a `http_receive_handle_body` y el parser se reinicia con `llhttp_reset ()`;
- libera `mpart_parser` y `file_stats`;
- destruye el `HttpRequest`: los archivos, y los deleters de `decoded_data` / `custom_data`;
- crea uno nuevo en la arena reiniciada.

**La decisión:**

```c
static bool http_receive_keep_alive (const HttpConnection *connection, const HttpReceive *receive) {

	return (receive->http_cerver->keep_alive)                                    // default: true en EVENTS
		&& (receive->keep_alive_requested)                                        // llhttp: 1.1 sin close, 1.0 con keep-alive
		&& (connection->n_requests < receive->http_cerver->keep_alive_requests)  // 2^10
		&& (receive->responded) && (receive->framed)                             // Content-Length o chunked completo
		&& (receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED)            // body completo (un rechazo cierra)
		&& (!cerver_is_stopping (receive->http_cerver->cerver));

}
```

- **La cabecera:** lo que se conoce antes de enviar la decide. Va `Connection: close` cuando se cierra; nada en 1.1 al
  mantener; `Connection: keep-alive` en 1.0.
- **Una respuesta sin delimitar** fuerza el cierre.
- **Un stop durante el handler** cierra después de la respuesta completa.
- **Pipelining:** las peticiones se responden en orden desde `pending`. Hoy se descarta todo después de la primera
  (`test/http/receive.c` lo prueba con «pipelined requests», que pasa a esperar las dos respuestas).
- **La regla anti-502 detrás de un proxy:**
  - el idle de cerver (`CERVER_KEEP_ALIVE_TIMEOUT`, default 2^7 = 128 s) es **mayor** que el `keepalive_timeout` del
    upstream del proxy (60 s en nginx);
  - el `keepalive_requests` del proxy (1000 en nginx) es **menor** que el de cerver (2^10);
  - así el proxy siempre cierra primero una conexión ociosa;
  - si cerver llega a su máximo, lo anuncia con `Connection: close` en esa respuesta.
- **El drenado:** FIN a las conexiones ociosas. El proxy las saca de su caché al ver el EOF.
- **nginx en los tests:** `test/nginx/` pasa a `proxy_http_version 1.1` + `proxy_set_header Connection ""`. Hoy su
  `keepalive 32` solo funciona porque cada respuesta dice close.

**La API:**

```c
CERVER_EXPORT void http_cerver_set_keep_alive (HttpCerver *http_cerver, bool enable);          // true en EVENTS
CERVER_EXPORT void http_cerver_set_keep_alive_timeout (HttpCerver *http_cerver, unsigned int seconds);   // 2^7
CERVER_EXPORT void http_cerver_set_keep_alive_requests (HttpCerver *http_cerver, unsigned int max);      // 2^10
```

#### 8.4.4b F4b — La forma completa del keep-alive (2.1b-19)

**Implementado en la 2.1b-19.** La siguiente petición de una conexión conservada la leen, la parsean y la contestan los
hilos del pool de la petición anterior, sin su loop. Es por default con EVENTS y keep-alive, y
`http_cerver_set_keep_alive_pool_read (false)` vuelve a la 2.1b-18. Se hicieron y se midieron las dos formas del
punto 12 de §8.4.4:

1. **A, el loop entrega la ociosa:** el loop que recibe el reporte de una ociosa (su socket ya está silencioso,
   `EPOLLONESHOT`, sin syscall) le da al pool de su carril un job nuevo, `HTTP_CONNECTION_JOB_READ`, y el hilo hace un
   `recv ()` sin esperar y sigue el camino del hilo que sigue a su conexión (`http_connection_follow_received ()`):
   la contesta, o la regresa con `READING`, `PAUSED` o `FAILED`. Sin bytes, la conexión vuelve a ociosa; con el
   cliente ido, se termina en el hilo. Si el pool está lleno, si hay estacionadas en ese carril o si el loop rechaza,
   el loop la lee él mismo. Siguen siendo tres cruces de hilos.
2. **B, los hilos del pool esperan en las ociosas:** el thpool tiene un waiter opcional (`ThpoolWaiter`,
   `thpool_set_waiter ()`): sin jobs en su cola, cada hilo espera en un poller contado de su pool
   (`src/cerver/events/idle.c`, un eventfd con `EFD_SEMAPHORE`), donde se arman las ociosas cuya última petición fue
   de ese pool. El hilo que recibe un socket reclama la conexión con el mutex de las ociosas de su loop
   (`http_connection_reported ()`) y la atiende como en A. Son dos cruces: el del cliente y el del hilo. La cola del
   thpool siempre va primero, y una petición que llega con todos los hilos ocupados la toma su loop en su chequeo
   de las ociosas (`event_idle_rescue ()`), así espera su lugar o recibe su 503 como cualquier otra.

**Lo que la implementación cambió contra el diseño del punto 12:**

- **La auth antes del body la corre el hilo** cuando la petición es de su pool (también el hilo que sigue a su
  conexión): ya no regresa `PAUSED` para que el loop la mande como otro job.
- **Las estacionadas van primero:** un hilo que reclama una ociosa de un carril con estacionadas se la deja a su loop
  (`HTTP_CONNECTION_OUTCOME_REPORTED`), que la lee y la estaciona detrás.
- **La memoria de una conexión no se libera mientras su loop corre:** un hilo puede tener el puntero de una que su
  loop cerró. La que las recicladas no guardan pierde su arena y sus búferes y conserva su struct
  (`EventLoop::stripped`).
- **Cada `EventSource` sabe en qué poller está** (`event_poller_watch ()` lo mueve entre el del loop y el del pool).
- **Los waiters arrancan después de los hilos de los loops** y se quitan al final de `event_loop_group_finish ()`;
  el grupo se borra después del `thpool_destroy ()`.
- **El job `READ` de A queda para los loops sin grupo** (el despachador manual de los tests y el fuzzer).

**El backlog que entró:** el histograma `cerver_http_pool_parked_seconds{pool}`; la pausa del accept de 2^4 ms
(`EventLoop::accept_resume`) en lugar de un tick; los pares del query y del formulario en la arena de la petición
(`query_params` y `body_values` solo los crean sus getters, y `performance.sh` mide un GET con dos params); el send
timeout de `disconnect.c` escalado; la espera del registro antes del stop de `test_client_reconnect`; el timeout del
connect de T11; los paréntesis de `test/test.h`.

**Las cifras** (las comparaciones de `test/performance.sh`, el servidor de benchmarks de 4 hilos y 1 hilo de I/O, la
mediana de 5 cargas de cada modo tomadas por turnos, con la carga de otra sesión en la máquina: solo valen las
razones de una misma corrida). Las conexiones conservadas contra una conexión por petición, y EVENTS contra THREADS
con una conexión por petición:

| Caso | A, conservadas | B, conservadas | A, EVENTS / THREADS | B, EVENTS / THREADS |
|---|---|---|---|---|
| GET, 8 conexiones | 161 % | 186 % | 100 % | 96 % |
| POST JSON, 8 conexiones | 148 % | 183 % | 103 % | 97 % |
| GET, 64 conexiones | 165 % | 181 % | 110 % | 92 % |
| POST JSON, 64 conexiones | 137 % | 171 % | 109 % | 91 % |

**Gana B:** pasa el mínimo del 150 % en los cuatro casos (A falla dos). Su primera versión despertaba a un hilo con
cada job que entraba a la cola mientras otros esperaban en el waiter, y esos despertares quedaban de más cuando un
hilo ocupado tomaba el job por sí mismo: EVENTS contra THREADS con una conexión por petición bajó a 82–96 % (el POST
con 64 conexiones, debajo del 90 %). Con la cuenta de los despertares (`Thpool::waiter_wakes`: un job solo pide uno
cuando esperan más hilos que despertares hay, y `ThpoolWaiter::wait` dice si consumió uno, `THPOOL_WAITED_WOKEN`)
quedó en 91–97 %: lo que falta es lo que cuesta despertar un hilo desde epoll y no desde un futex.

**La API** (`@since 2.1b-19`): `http_cerver_set_keep_alive_pool_read ()` y `HTTP_CERVER_DEFAULT_KEEP_ALIVE_POOL_READ`
en `http/core/limits.h` y `http.h`; `ThpoolWaiter`, `thpool_set_waiter ()` y `thpool_get_num_threads_waiting ()`
(`CERVER_PRIVATE`) en `threads/thpool.h`.

**Los tests:** la región `kept` de `test/http/receive.c` (el job `READ` con el despachador manual: la lee el pool,
llega incompleta, la autoriza, no se puede parsear, el pool sin lugar o un loop que rechaza, un job descartado),
`test/http/keepalive.c` (`test_keepalive_events_pool_read`, con los hilos esperando en el waiter;
`test_keepalive_events_pool_busy`, con el único hilo ocupado), `test/threads/thpool.c` (el waiter, su destroy y sus
argumentos) y `test_pools_wait` (el histograma).

#### 8.4.5 F5 — Pools nombrados, health y métricas (2.1b-17)

**Implementado en la 2.1b-17.** Un cerver web tiene, además de su thpool (el pool `default`), los pools con nombre
que se le crean; cada ruta corre en el pool que eligió su endpoint o uno de sus grupos, y el cerver contesta él
mismo una ruta de salud y una de disponibilidad. El diseño de abajo es el del plan; lo que la implementación
cambió contra él:

1. **`HttpPool` es opaco** (`include/cerver/http/core/pool.h`, su struct en `src/cerver/http/core/internal.h`). El
   primero de un cerver es siempre `default`: no tiene thpool propio, toma el del cerver cuando arranca, con sus
   hilos, su cola, su política y su espera (`cerver_set_thpool_*`, `cerver_set_overload_*`). Los demás crean su
   `Thpool` en `http_cerver_init ()` (hilos `thpool-<nombre>-N`). Un cerver tiene hasta `HTTP_CERVER_POOLS_SIZE`
   (2^4) pools y solo se crean antes de arrancar.
2. **La política y la espera de un pool son las de su cerver hasta que se fijan** (`http_pool_overload_policy ()`,
   `http_pool_wait_timeout ()`): no hay un default propio de 2^5 s para la espera.
3. **La setting:** `HTTP_ROUTE_SETTING_POOL` guarda el nombre (`HttpRouteSettings::pool_name`) y se hereda del
   grupo más cercano que la fijó; el pool se busca al compilar el árbol (`http_tree_resolve_pool ()`). Un nombre
   que ningún pool tiene es un error del árbol y el cerver no arranca; uno más largo que un nombre de pool es un
   error al fijarlo. `NULL` o `default` regresan una ruta al thpool del cerver. Las rutas compat guardan su nombre
   (`HttpRoute::pool_name`) y sus hijos no lo heredan.
4. **Un carril por pool en cada loop** (`EventLane`, `src/cerver/events/internal.h`): el despachador de su pool y
   su propia FIFO de estacionadas, en la posición del pool en su cerver. La conexión elige su carril cada vez que
   entrega un trabajo (`http_connection_pool_select ()`), también el de su auth custom. Un pool lleno estaciona o
   rechaza solo sus peticiones, con su política y su espera; las de los otros carriles se despachan. Un lugar que
   se libera despierta solo a los loops con estacionadas **de ese pool** (`event_loop_space (loop, lane)`).
5. **El drenado:** quiesce de los loops → `thpool_drain ()` del thpool del cerver → el de cada pool con nombre,
   con una deadline común entre ellos (`http_cerver_pools_drain ()`) → finish. Sus hilos terminan con los del
   thpool (`http_cerver_pools_end ()`).
6. **THREADS:** los pools con nombre no arrancan (con un warning) y cada petición la atiende el hilo de su
   conexión, como antes. Health y ready sí existen: las contesta ese hilo, con otro warning, así que esperan un
   hilo como cualquier petición.
7. **Health y ready** son dos despachos nuevos (`HTTP_RECEIVE_DISPATCH_HEALTH` / `_READY`) que se eligen antes del
   árbol con la ruta exacta (sin la query) y GET o HEAD; no tienen endpoint, ni auth, ni stats de ruta. Son
   respuestas cortas: con EVENTS las contesta el loop y conservan la conexión. Health contesta 200 siempre; ready
   contesta 200, o 503 con `Retry-After` (una respuesta normal, **no cierra la conexión**) cuando algún pool con
   hilos tiene su cola llena o peticiones estacionadas, o cuando el cerver se detiene (`http_cerver_is_ready ()`).
8. **Las métricas** son aditivas: las `cerver_thpool_*` siguen siendo las del thpool del cerver, **sin etiqueta**
   (no hay incompatibilidad), y cada pool con hilos tiene las suyas con la etiqueta `pool`:
   `cerver_http_pool_threads`, `_threads_working`, `_queued`, `_parked`, `_jobs_total`, `_parked_total` y
   `_unavailable_total`. Además `cerver_http_connections`, `cerver_http_connections_idle` y
   `cerver_http_connections_accepted_total` (solo con event loops), y `cerver_http_health_requests_total`,
   `cerver_http_ready_requests_total` y `cerver_http_not_ready_requests_total`.
9. **Los histogramas y los uploads:**
   - `cerver_http_pool_wait_seconds` y `cerver_http_pool_run_seconds` con la etiqueta `pool`: los histogramas del
     thpool de cada pool (cubetas de 2^i ms), como los `cerver_thpool_*_seconds` del thpool del cerver. La espera
     es la de la cola del pool; el tiempo que una petición pasa estacionada en su loop no está en ella (se ve en
     `cerver_http_pool_parked` y `_parked_total`).
   - `cerver_http_connection_requests`: las peticiones que atendió cada conexión que terminó, en cubetas de 2^i
     hasta 2^10 (el default de `keep_alive_requests`) y `+Inf`; su suma son las peticiones y su cuenta las
     conexiones. La cuenta `http_cerver_connection_ended ()` una vez por conexión, en el dueño que la termina: el
     loop o el hilo del pool que la cerró (`http_connection_request_release ()`), o su hilo en THREADS
     (`cerver_receive_http_end ()`; una conexión que regresa al thpool a esperar no ha terminado, y una que el
     thpool descarta ahí se cuenta con las peticiones que llevaba). Una conexión sin peticiones no se cuenta.
   - `cerver_http_uploads_write_seconds_total` y `cerver_http_uploads_write_bytes_total`: el tiempo y los bytes
     de los archivos que el cerver escribió (`http_receive_mpart_file_write ()`, dos lecturas del reloj monotónico
     por cada trozo). Con event loops esa escritura corre en el loop (§8.4.3): este contador es la medida de cuánto
     lo bloquea el disco.
   - **El JSON de las rutas de admin** (`cerver/stats`) tiene `pools` (un objeto por pool con hilos: `name`,
     `threads`, `working`, `queued`, `parked`, `n_jobs`, `n_parked`, `n_unavailable`), `connections` (`n_reused`,
     `n_ended`, `n_requests`, y con event loops `open`, `idle` y `n_accepted`), `n_health_requests`,
     `n_ready_requests`, `n_not_ready_requests`, `uploads_write_microseconds` y `uploads_write_bytes`.

**La API** (`@since 2.1b-17`): `http_cerver_pool_create ()`, `http_cerver_pool_get_with_name ()`,
`http_pool_get_name ()`, `http_pool_set_queue_size ()`, `http_pool_set_overload_policy ()`,
`http_pool_set_wait_timeout ()`, `http_cerver_set_health_route ()`, `http_cerver_set_ready_route ()` y
`http_cerver_is_ready ()` en `include/cerver/http/core/pool.h`; `http_group_set_pool ()` y
`http_endpoint_set_pool ()` en `routes/tree.h`; `http_route_set_pool ()` en `routes/route.h`.

**Los tests:** `test/http/pools.c` (la API y sus límites; la herencia y las rutas compat; un pool desconocido en
un endpoint, un grupo y una ruta compat; cada ruta y su auth en los hilos de su pool; el aislamiento con un pool
lleno que rechaza; la espera propia de un pool con sus estacionadas en su carril; el drenado con trabajos en dos
pools; THREADS sin pools; health y ready con todos los hilos ocupados, HEAD, la query y los contadores; las
métricas), el par de integración `web/pools` en los dos modelos, y el fuzzer `tree` con la setting. El servidor de
los benchmarks toma `BENCH_POOL` (los hilos de un pool para `GET /slow`) y tiene `/health` y `/ready`.

##### El diseño del plan

**Los pools nombrados (decisión).**

- `HttpPool` es un wrapper sobre el `Thpool` actual (ring buffer, `reject`, `drain`). El default es el thpool de hoy
  (`CERVER_POOL_THREADS`).
- Un grupo, un endpoint o una ruta compat elige su pool. Cada pool tiene su cola, su política y su `wait_timeout`.
- Un pool desconocido es un error de registro (`http_tree_error`), como un CIDR inválido.
- En THREADS, pools y health se ignoran con un warning.
- Uso previsto: aislar los handlers de minutos en su propio pool, para que las rutas rápidas y el healthcheck no
  compitan con ellos.

**La ruta de salud nativa (decisión).**

- `http_cerver_set_health_route` responde 200 precompilado **desde el loop**, sin pool: mide «el proceso vive».
- `http_cerver_set_ready_route` responde 503 si algún pool está lleno o estacionando: mide la saturación.

**Las métricas** (en `cerver/metrics`):

- conexiones abiertas e IDLE;
- reusos de keep-alive;
- peticiones por conexión;
- cola, estacionadas y espera (histograma) por pool;
- tiempo de escritura de uploads;
- respuestas que faltaron.

**La API:**

```c
CERVER_EXPORT HttpPool *http_cerver_pool_create (HttpCerver *http_cerver, const char *name, unsigned int n_threads);
CERVER_EXPORT void http_pool_set_queue_size (HttpPool *pool, unsigned int size);
CERVER_EXPORT void http_pool_set_overload_policy (HttpPool *pool, CerverOverloadPolicy policy);
CERVER_EXPORT void http_pool_set_wait_timeout (HttpPool *pool, unsigned int seconds);          // 2^5
CERVER_EXPORT void http_group_set_pool (HttpGroup *group, const char *name);                   // heredable
CERVER_EXPORT void http_endpoint_set_pool (HttpEndpoint *endpoint, const char *name);
CERVER_EXPORT void http_route_set_pool (HttpRoute *route, const char *name);                   // compat
CERVER_EXPORT void http_cerver_set_health_route (HttpCerver *http_cerver, const char *path);
CERVER_EXPORT void http_cerver_set_ready_route (HttpCerver *http_cerver, const char *path);
```

#### 8.4.6 F6 — WebSocket

El merge de `ws` en F0 fue `-s ours`, así que su `websockets.c` solo vive en la historia
(`git show ws:src/cerver/http/websockets.c`); F6a escribió WebSocket de nuevo, y hasta ella una ruta con el modifier
`HTTP_ROUTE_MODIFIER_WEB_SOCKET` y una petición con `Upgrade` respondían 501. WebSocket entra en dos partes.

**De `ws` se reusan como referencia:**

- el handshake (`Sec-WebSocket-Key` + GUID, SHA-1 con la API EVP de OpenSSL 3, base64, 101);
- el encoder de frames (`http_web_sockets_send_compile_frame`).

**Se reescriben:**

- el parser de frames: incremental entre lecturas, con la máscara obligatoria del cliente, `max_frame` /
  `max_message` (cierre 1009), fragmentación y UTF-8 en los de texto;
- ping/pong automáticos con timer;
- close con código y su timeout.

##### F6a — WebSocket sobre hilos (2.1b-9)

Corre con el handler de hoy (thpool), sin el loop. **Implementada y validada.** El código está en
`src/cerver/http/websockets/` (headers espejo en `include/cerver/http/websockets/`):

| Módulo | Contenido |
|---|---|
| `text.c` | UTF-8 incremental (estado entre fragmentos, sin overlong, surrogates ni > U+10FFFF, falla en el primer byte malo) |
| `frame.c` | El encoder (la longitud mínima, la máscara) y el parser incremental (los bytes de un frame en muchas lecturas, muchos frames por lectura, desenmascarado por tramos) |
| `message.c` | Las reglas de los mensajes sin sockets: fragmentos y controles intercalados, el close (1002 / 1007), `max_message` (1009, también descomprimido), streaming |
| `handshake.c` | El accept (SHA-1 de EVP), la llave de 16 bytes, los tokens en listas, los subprotocolos |
| `deflate.c` | permessage-deflate (RFC 7692): la negociación en las dos puntas, context takeover y ventanas, el inflate acotado; sin zlib no se negocia. zlib no comprime raw con ventana 2^8: desde la 2.1b-21 se acepta y se comprime con 2^9 (W11) |
| `settings.c` | Los handlers y las opciones, heredables por los grupos uno por uno |
| `websocket.c` | `HttpWebSocket`: referencias, su hilo (`poll` del socket y un `eventfd`), los envíos, el cierre, ping / pong, la entrega desde el pool |
| `registry.c` | Las conexiones de cada cerver, el tope (con reservas antes del 101), salas, broadcast, `for_each`, stats |
| `client.c` | `HttpWebSocketClient`: URL, un connect por dirección resuelta, el handshake verificado (RFC 6455 §8.4.1), headers, subprotocolos, deflate, connect síncrono y asíncrono, reconexión con backoff y jitter |

- **El upgrade:** se valida antes del body en `on_headers_complete` (después de la auth del endpoint): 400, 426 con
  `Sec-WebSocket-Version: 13`, 403 (Origin) y 503 (el tope). En `on_message_complete` corren los middlewares before,
  `on_upgrade ()` (rechaza con su status, elige el subprotocolo, pone los datos y adopta el `decoded_data`) y el 101
  crudo (sin `Content-Length` ni `Connection: close`). Los bytes que llegaron pegados a la petición pasan a la
  conexión. Una petición sin upgrade va al handler del endpoint, o 426 sin él.
- **El hilo:** después del 101, `cerver_receive_http` entrega la conexión a un hilo propio de `connection_threads`
  (el drenado lo espera); el hilo del pool queda libre.
- **El envío (decisión):** escritura directa con un `send_mutex` por frame y un `message_mutex` por mensaje (los de
  streaming lo sostienen de `send_begin` a `send_end`), con deadline (`send_timeout`); un envío que vence falla la
  conexión. Los controles pasan entre los frames de un mensaje. El broadcast usa un timeout corto por conexión. La
  cola de salida escrita por el loop queda para F6b.
- **El apagado:** el drenado manda 1001 a cada conexión y corta las que no terminan antes de la gracia.
- **La API vieja:** una `HttpRoute` con el modifier sigue en 501, con un warning (decisión: WebSocket solo con
  endpoints y grupos).
- **Las métricas:** `cerver_websocket_*` en `cerver/metrics` y `websockets` en el admin.

**La validación:** `test/bin/websockets` (37 unidades, 17 de servidor y 7 de cliente) con gcc, ASan + UBSan, TSan,
valgrind y `::1`; la región del upgrade de `test/http/receive.c` partida en cada byte; los fuzzers `frame` y
`handshake` (y `request` con un endpoint WebSocket); autobahn-testsuite (`test/autobahn/run.sh`) en el servidor y en el
cliente: 517 casos cada uno, 514 OK y 3 INFORMATIONAL, sin NON-STRICT, FAILED ni UNIMPLEMENTED; el par `web/websocket`
en las dos familias; nginx con `Upgrade`; `performance.sh` con 0 asignaciones por mensaje y ~1.9 M mensajes/s
(`benchmarks/messages.c`); `benchmarks/frames.c`.

##### F6b — WebSocket sobre el loop (2.1b-21)

**Implementada.** El roadmap de la beta tiene sus decisiones; `incompatibilities.md` «2.1b-21» tiene cada ruptura.

**El loop lee y el pool entrega.** En EVENTS, después del 101 la conexión pasa a su loop (`websockets/loop.c`), sin un
hilo propio:

- el loop lee en su búfer, parsea, contesta los pongs y lleva el handshake del close;
- los eventos de una lectura (open, mensajes, fragmentos, ping, pong, drain, end) van en lote a un job del pool del
  endpoint;
- un solo job a la vez por conexión, en orden, con `EPOLLIN` apagado mientras corre;
- el timer de ping, pong y close está en la rueda del loop;
- el loop no termina mientras tenga una conexión (`n_web_sockets`).

**Entre dos jobs la conexión espera en el poller de su pool** (el patrón de F4b, una decisión tomada en la
implementación para el rendimiento):

- el hilo que terminó un job espera un momento (2^18 ns) el siguiente frame de su conexión, y lo lee, lo parsea y lo
  entrega él mismo, como el hilo de una conexión en THREADS;
- si no llega, la conexión se arma una vez en el poller del pool (`HttpWebSocketPark`, que vive en su loop y se libera
  con él), y el primer hilo del pool que no tiene un job la toma;
- un hilo que conserva su conexión mira su pool cada 2^4 mensajes, y si ningún hilo espera también espera por él,
  así una conexión no deja esperando a las demás;
- el loop la recupera para sus timers (cada intervalo de ping), su fin, el go-away, el stop y su `on_drain ()`, y la
  lee él mismo cuando los hilos del pool no esperan.

**El rendimiento** (`performance.sh`, ping-pong de 64 bytes, en una máquina de 10 núcleos):

- con un pool de un hilo por núcleo y 8 conexiones, la mediana de EVENTS fue el 93 % de THREADS, que tiene un hilo por
  conexión;
- antes del estacionamiento era el 8 al 12 %;
- con más conexiones que hilos (64 con 10) queda en el 22 % y se mide sin fallar: el backlog §43 lo tiene.

**La cola de salida (A5)** es la misma en los dos modelos y en el cliente:

- `http_web_socket_send ()` se llama desde cualquier hilo y encola: con la cola vacía, el servidor escribe directo y
  deja el resto;
- el dueño de la conexión (el loop con `EPOLLOUT`, el hilo con `POLLOUT`) escribe lo que queda;
- es de 2^20 bytes por default, heredable;
- cuando no cabe un mensaje: `DROP` (el default) o `CLOSE` con 1008;
- arriba de la mitad el envío regresa `BACKPRESSURE`, y `on_drain ()` corre al vaciarse;
- los envíos regresan `HttpWebSocketSendResult`, y el broadcast ya no tiene timeout.

**Lo demás de la beta:**

- el registro después de `on_open ()` (S7) y los ids por proceso (A9);
- las salas como índice del registro (A14), con `HttpWebSocketTarget`;
- el transporte (A24);
- los settings como objeto (A7);
- W4, W7 / S10 y W11;
- el almacenamiento opaco del parser (A22 / V6).

En THREADS cada conexión sigue en su hilo propio (F6a), con la misma API y la misma cola. Detrás de un proxy van
`Upgrade` / `Connection "upgrade"` y un `proxy_read_timeout` mayor que el ping.

#### 8.4.7 F7 — Auth asíncrona (2.1b-24)

- **Una auth custom que consulta otro servicio por HTTP** deja de ocupar un hilo: un cliente `curl_multi` integrado al
  loop, con `CURLMOPT_SOCKETFUNCTION` / `CURLMOPT_TIMERFUNCTION` sobre el `epoll` y la rueda de timers.
- **La conexión espera en `AUTH` sin hilo,** con un pool de conexiones persistentes por loop.
- **El fallback:** la etapa en el pool, para una auth custom que no usa ese cliente.

##### 8.4.7.1 Lo que hizo F7 (2.1b-24)

El diseño de arriba, con lo que la implementación cambió (las decisiones se tomaron con el usuario al planear la beta):

- **libcurl es opcional:** `CURL=1` compila la auth remota (`-D CERVER_CURL`, `-l curl`); sin él,
  `http_auth_request ()` devuelve 1 y el loop no tiene nada de esto. Las imágenes y el CI compilan con `CURL=1`.
- **La API** es un callback de reanudación (`cerver/http/security/remote.h`): la auth custom llama
  `http_auth_request ()` con la petición y un `on_response ()` que decide con la respuesta, y devuelve lo que devuelve
  (`HTTP_AUTHENTICATION_PENDING` en un loop). `HTTP_ROUTE_AUTH_TYPE_MAP` no cambia.
- **Tres caminos esperan en el loop,** no uno: el job que autoriza antes del body, el job que despacha una petición sin
  body (la auth y el despacho en el mismo job) y el hilo que sigue su conexión. La conexión espera en un estado del
  loop (`REMOTE`), no en `AUTH` (que es del pool); `on_response ()` corre en un hilo del pool, nunca en el loop, y el
  job sigue donde se quedó (lo que falta de las cabeceras, o el despacho). Las demás (con body, en THREADS) son
  síncronas: un easy handle por llamada.
- **Los timers de libcurl** son una deadline propia del loop, que entra en su espera: la rueda tiene ticks de 2^8 ms.
- **El pool de conexiones** es el del multi de cada loop: 2^5, y 2^4 por destino.

#### 8.4.8 F8 — TLS

TLS en proceso para **todos los cervers TCP** (`CUSTOM`, `GAME`, `WEB`, `FILES`, `BALANCER`) y para los clientes (el
cliente TCP, el cliente WebSocket con `wss://` y el cliente HTTP de F9a). UDP queda fuera (DTLS no está en el alcance).
Se parte como WebSocket:

- **F8a (2.1b-22): sobre hilos y en los clientes.** No necesita el loop: el handshake y los registros corren en el hilo
  que hoy hace `recv`, con las deadlines que ya existen.
- **F8b (2.1b-23): en el loop.** El mismo `SSL *` en la máquina de estados de EVENTS, no bloqueante.

##### 8.4.8.1 Los requisitos (las RFC)

| RFC | Qué exige o recomienda | Cómo lo cumple cerver |
|---|---|---|
| 8446 (TLS 1.3) | El handshake, los registros, `close_notify`, `KeyUpdate`, sin renegociación | OpenSSL 3; `close_notify` en el cierre ordenado; `KeyUpdate` lo maneja OpenSSL |
| 9325 (BCP 195) | TLS 1.2 como mínimo, 1.3 preferido; solo AEAD con forward secrecy; sin compresión ni renegociación insegura; extended master secret en 1.2 | El default de §8.4.8.3 |
| 8996 | Sin TLS 1.0 ni 1.1 | `SSL_CTX_set_min_proto_version (TLS1_2_VERSION)`, sin opción para bajarlo |
| 6066 (SNI) | El nombre del servidor en el ClientHello | Varios certificados por cerver, elegidos en el `client_hello_cb` |
| 7301 (ALPN) | La negociación del protocolo | `http/1.1` y, con F9a, `h2`; sin ALPN se asume `http/1.1`; un ALPN que no coincide cierra con `no_application_protocol` |
| 7627 | Extended master secret en 1.2 | Exigido (`SSL_OP_NO_EXTENDED_MASTER_SECRET` nunca) |
| 5746 | La indicación de renegociación | Renegociación desactivada (`SSL_OP_NO_RENEGOTIATION`) |
| 6960 / 6066 §8.8 | OCSP stapling | Opcional, §8.4.8.6 |
| 8446 §8.8 | El replay de 0-RTT | 0-RTT apagado por default; opt-in solo para métodos idempotentes, con `425 Too Early` (RFC 8470) |
| 5280, 9525 (antes 6125) | La validación del certificado del servidor en un cliente y su identidad (DNS / IP en el SAN, sin el CN) | `SSL_set1_host` / `X509_VERIFY_PARAM_set1_ip_asc`; la cadena contra el almacén del sistema o un CA propio |
| 8740 | TLS 1.3 con HTTP/2: sin autenticación post-handshake | No se usa la post-handshake auth en conexiones h2 |
| 9113 §9.2 | Las reglas de TLS para HTTP/2 (1.2+, SNI, sin compresión ni renegociación, la lista negra de cifrados en 1.2) | El default de §8.4.8.3 ya las cumple; una conexión h2 con un cifrado prohibido cierra con `INADEQUATE_SECURITY` |

##### 8.4.8.2 La arquitectura

**Un transporte por `Socket`.** Hoy la E/S está repartida: `recv` en `handler.c` (TCP y HTTP), `client.c`,
`http/websockets/{websocket,client}.c`; los envíos pasan por `socket_send_*` (`socket.c`); los archivos por `sendfile`
y `splice` (`files.c`). F8a los junta detrás de un transporte:

```c
// include/cerver/tls/transport.h
typedef struct SocketTransport {
	ssize_t (*receive) (struct _Socket *socket, void *buffer, size_t size);           // como recv (), EAGAIN / 0 / -1
	u8 (*send_vector) (struct _Socket *socket, struct iovec *parts, int n_parts, const struct timespec *deadline);
	u8 (*send_file) (struct _Socket *socket, int file_fd, off_t offset, size_t size, const struct timespec *deadline);
	bool (*pending) (const struct _Socket *socket);                                    // bytes ya descifrados
	void (*shutdown) (struct _Socket *socket);                                         // close_notify + shutdown
} SocketTransport;
```

- `Socket` gana un `const SocketTransport *transport` (el plano por default, sin costo) y un `struct TlsConnection *tls`.
- **Cada `recv` directo pasa a `socket_receive ()`** y cada espera con `poll` consulta antes `transport->pending ()`:
  con TLS puede haber un registro ya descifrado en OpenSSL y el fd no estar legible (el hilo de WebSocket y la
  recepción de HTTP lo necesitan).
- **Los envíos** siguen en `socket_send_*_until`: con TLS, `SSL_write_ex` sobre los iovec copiados a un búfer por hilo
  (TLS no tiene `writev`), con `SSL_MODE_ENABLE_PARTIAL_WRITE` y `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`, y el mismo
  `poll (POLLOUT)` / `POLLIN` hasta la deadline (`SSL_ERROR_WANT_READ` en un envío espera lectura).
- **Los archivos:** con kTLS, `SSL_sendfile ()`; sin kTLS, lectura a un búfer y `SSL_write_ex` (sin `sendfile` ni
  `splice` de cero copias; los uploads por `splice` pasan a lectura con `SSL_read_ex`).
- **El handshake** corre en el hilo que hoy recibe, antes de la primera lectura, con su propia deadline
  (`CERVER_TLS_HANDSHAKE_TIMEOUT`, 2^3 s): en THREADS el socket se queda no bloqueante y se espera con `poll` como los
  envíos; un handshake que falla o vence se cuenta y se cierra sin respuesta.
- **El modelo POLL** (el `poll` de un hilo del core): el handshake se hace en el thpool de recepción la primera vez que
  el fd está legible, para no bloquear el `poll` principal; hasta que termina el fd no vuelve al conjunto.
- **El cierre:** `close_notify` en el cierre ordenado (respuesta completa, drenado, 1000 / 1001 de WebSocket), sin
  esperar el del otro lado; un cierre sin `close_notify` del cliente en medio de una petición cuenta como hoy (vanished).
- **Los clientes:** `client.c` (TCP), `http/websockets/client.c` (`wss://`) y el cliente HTTP de F9a comparten
  `tls_client_*`: SNI con el host de la URL, ALPN, la verificación de §8.4.8.1 y una caché de sesiones por destino.

##### 8.4.8.3 La configuración (el default seguro)

```c
// include/cerver/tls/tls.h
typedef struct TlsSettings TlsSettings;            // opaco, uno por cerver o por cliente

CERVER_EXPORT TlsSettings *tls_settings_create (void);
CERVER_EXPORT void tls_settings_delete (TlsSettings *settings);

// el certificado y la llave: archivos PEM o una URI de un provider de OpenSSL 3 ("pkcs11:...", §8.4.8.7);
// varios pares por settings, elegidos por SNI; el primero es el default
CERVER_EXPORT u8 tls_settings_add_certificate (
	TlsSettings *settings, const char *certificate_chain, const char *private_key
);

CERVER_EXPORT void tls_settings_set_min_version (TlsSettings *settings, TlsVersion version);   // TLS_VERSION_1_2 (default) | _1_3
CERVER_EXPORT u8 tls_settings_set_ciphers (TlsSettings *settings, const char *tls12, const char *tls13);
CERVER_EXPORT u8 tls_settings_set_groups (TlsSettings *settings, const char *groups);           // X25519MLKEM768:X25519:P-256 …
CERVER_EXPORT u8 tls_settings_set_client_ca (TlsSettings *settings, const char *ca_file, const char *ca_path);
CERVER_EXPORT void tls_settings_set_client_verify (TlsSettings *settings, TlsClientVerify mode);  // NONE | OPTIONAL | REQUIRED

CERVER_EXPORT u8 cerver_set_tls (Cerver *cerver, TlsSettings *settings);   // el cerver toma los settings
```

- **El default** (RFC 9325): TLS 1.2 y 1.3; en 1.2 solo ECDHE con AES-GCM o ChaCha20-Poly1305; en 1.3 los tres
  cifrados de la RFC; grupos `X25519MLKEM768` (si OpenSSL lo trae), `X25519`, `P-256`, `P-384`; sin compresión, sin
  renegociación, extended master secret, `SSL_OP_CIPHER_SERVER_PREFERENCE` en 1.2, `SSL_OP_NO_TICKET` solo si se
  apagan los tickets. Todo cambio del default con un warning al arrancar si baja la seguridad.
- **Un cerver con TLS** escucha solo TLS en su puerto (sin detección de texto plano en el mismo puerto); un cerver puede
  tener un segundo listener plano en otro puerto si la aplicación lo crea aparte.
- **Validación al arrancar** (como las rutas): el certificado contra su llave, la cadena, la fecha (un certificado
  vencido detiene el arranque; uno que vence en menos de 2^4 días deja un warning), cada SNI duplicado; un error detiene
  `cerver_start`.

##### 8.4.8.4 SNI y mTLS

- **SNI:** `SSL_CTX_set_client_hello_cb` elige el `SSL_CTX` del certificado cuyo SAN coincide (exacto, luego comodín de
  un nivel); sin coincidencia, el default. El nombre queda en la conexión y en el `HttpRequest` (`request->tls.server_name`).
- **mTLS** (`TlsClientVerify`): `NONE` (default), `OPTIONAL` (pide el certificado y lo verifica si llega), `REQUIRED`
  (sin certificado válido el handshake falla). Por cerver, y en un cerver web también **por grupo y por endpoint**
  (`http_group_set_client_certificate (group, HTTP_CLIENT_CERTIFICATE_REQUIRED)`): como TLS 1.3 no renegocia, un
  endpoint `REQUIRED` en un cerver `OPTIONAL` responde 403 si la conexión no trae certificado (sin post-handshake auth,
  RFC 8740).
- **El certificado verificado** queda en la petición: sujeto, SAN, emisor, serie, huella SHA-256 y el PEM bajo demanda
  (`http_request_get_client_certificate ()`), y para la auth de un endpoint un nuevo `HTTP_AUTH_TYPE_CERTIFICATE`.

##### 8.4.8.5 La recarga sin reinicio

Los tres mecanismos son **opcionales y se eligen por configuración**; ninguno está activo por default:

```c
CERVER_EXPORT u8 cerver_tls_reload (Cerver *cerver);                                       // API explícita
CERVER_EXPORT void cerver_tls_set_reload_signal (Cerver *cerver, int signal_number);        // p. ej. SIGHUP; 0 lo apaga
CERVER_EXPORT void cerver_tls_set_reload_watch (Cerver *cerver, bool enable, unsigned int debounce_ms);  // inotify
```

- **La recarga** lee y valida todo de nuevo (§8.4.8.3) en un `SSL_CTX` nuevo; si falla, se queda el anterior y se
  loguea. Si pasa, se cambia con un puntero atómico y una referencia (`SSL_CTX_up_ref`): las conexiones nuevas usan el
  nuevo, las vivas terminan con el viejo, que se libera con la última.
- **La señal:** el hilo principal ya desbloquea las señales en `accept` / `poll`; la señal configurada marca una recarga
  pendiente que hace el mismo hilo (no el signal handler). Los hilos de cerver siguen bloqueando SIGINT / SIGTERM y
  ahora también la de recarga.
- **La vigilancia:** un hilo con `inotify` sobre los archivos y sus directorios (las renovaciones reemplazan con
  `rename`), con un debounce (default 2^10 ms) para esperar a que estén los dos archivos; en macOS, con `kqueue`.
- **Las métricas** de la recarga: intentos, fallas, la fecha de vencimiento de cada certificado
  (`cerver_tls_certificate_expiry_seconds`).

##### 8.4.8.6 Reanudación y OCSP

- **Session tickets** (default activo): las llaves de los tickets las genera cerver en memoria y rotan cada 2^12 s
  (la anterior sigue válida para descifrar un periodo más) con `SSL_CTX_set_tlsext_ticket_key_evp_cb`; varios procesos
  detrás de un balanceador pueden compartir las llaves con `tls_settings_set_ticket_keys ()` (archivo, rotado por la
  aplicación). Caché de sesiones del lado del servidor para TLS 1.2 sin tickets, acotada (2^12).
- **0-RTT** apagado. `tls_settings_set_early_data (settings, max_bytes)` lo activa; en un cerver web solo se acepta para
  GET / HEAD / OPTIONS sin body, y cualquier otra petición recibida como early data responde `425 Too Early`
  (RFC 8470) con `Early-Data: 1` disponible para el handler.
- **OCSP stapling** (`tls_settings_set_ocsp_stapling (settings, true)`): un hilo pide la respuesta OCSP al responder del
  AIA del certificado (o a una URL configurada), la valida y la renueva a la mitad de su validez; la respuesta se
  adjunta en `SSL_CTX_set_tlsext_status_cb`. Si el responder no contesta, el handshake sigue sin staple (no se rompe).
  `must-staple` en el certificado hace obligatorio tenerla: sin ella, un warning al arrancar.

##### 8.4.8.7 Llaves en un HSM o un provider

- La llave privada puede ser una URI que entienda un provider de OpenSSL 3 cargado por la aplicación
  (`tls_settings_load_provider (settings, "pkcs11", properties)`), abierta con `OSSL_STORE_open` (p. ej.
  `pkcs11:token=...;object=...`). cerver nunca lee la llave: el provider firma.
- Los tests usan SoftHSM2 con el provider PKCS#11 de OpenSSL dentro de la imagen de pruebas.

##### 8.4.8.8 kTLS

- **Opt-in** (`tls_settings_set_ktls (settings, true)`, Linux con el módulo `tls`): `SSL_OP_ENABLE_KTLS`; si el kernel
  lo acepta para la sesión, los archivos salen con `SSL_sendfile ()` (cero copias) y las lecturas siguen por OpenSSL.
  Si no está disponible, se loguea una vez y se sigue en espacio de usuario. Métrica: conexiones con kTLS en
  transmisión y en recepción.

##### 8.4.8.9 F8b: TLS en el loop

- El handshake es un estado de la conexión (`TLS_HANDSHAKE`) antes de `READ_HEADERS`: el loop llama `SSL_do_handshake`
  y re-arma `EPOLLIN` / `EPOLLOUT` según `SSL_ERROR_WANT_READ` / `WANT_WRITE`, con su timer en la rueda.
- La lectura usa `SSL_read_ex` en lugar de `recv`, y se repite mientras `SSL_pending` > 0 (con level-triggered el fd
  puede no volver a estar listo).
- Cuando el handler escribe desde el pool (F3), la conexión es suya: usa el mismo transporte con `poll` como en F8a.
  Lo que escribe el loop (respuestas cortas, frames de F6b) usa el búfer de salida y `EPOLLOUT`.
- El apagado manda `close_notify` en el drenado.

##### 8.4.8.10 Pruebas y gate

- **Unidades** con BIOs en memoria (un cliente y un servidor de cerver sin sockets): handshakes de 1.2 y 1.3, cada
  versión y cifrado prohibido rechazado, SNI con varios certificados, mTLS en los tres modos, tickets y su rotación,
  0-RTT y el 425, la recarga atómica bajo handshakes concurrentes, OCSP con un responder local (`openssl ocsp`), el
  provider PKCS#11 con SoftHSM2, kTLS cuando el kernel de la imagen lo tiene.
- **Interoperabilidad:** `curl`, `openssl s_client`, el cliente de cerver contra nginx con TLS, y **testssl.sh** contra
  un cerver con el default (cero hallazgos de severidad media o mayor).
- **Fuzz:** los registros y el handshake a través del par de BIOs (`test/fuzz/tls.c`), y la lectura de los PEM / URIs.
- **Los pares de integración** con TLS en las dos familias y los sanitizers; `disconnect.c` con TLS (cortes en medio del
  handshake y de un registro); `performance.sh` con handshakes por segundo (con y sin reanudación) y req/s con TLS.
- **Gate:** el de §8.5 más testssl.sh, la recarga bajo carga (0 errores en las conexiones vivas) y los handshakes que
  fallan contados por motivo.

##### 8.4.8.11 Lo que hizo F8a (2.1b-22)

El diseño de arriba, con lo que la implementación cambió (las decisiones se tomaron con el usuario al planear la beta):

- **La frontera con el proveedor, como en `labs`:** la interfaz de TLS del proveedor de la criptografía está en
  `src/cerver/crypto/provider.h` (`CryptoTlsContext`, `CryptoTlsSession`), y OpenSSL vive solo en
  `src/cerver/tls/openssl.c` (y el `crypto/openssl.c` de antes). La API no tiene nombres de OpenSSL: los cifrados van
  por su nombre IANA, las llaves por una ruta o una URI de un almacén (`tls_settings_set_key_store ()` en lugar de
  `tls_settings_load_provider ()`), y `tls_settings_set_ca ()` sirve a los dos lados.
- **El motor es un BIO propio sobre dos búferes** de cada `TlsConnection`, en lugar del BIO de socket de §8.4.8.2:
  OpenSSL solo cifra y descifra, y cerver hace las syscalls. El mismo motor sirve a F8b y a la L8 de `labs`, donde el
  anillo hace el I/O. No hay una tabla de funciones del transporte: `socket.c` pregunta por `Socket.tls`, y lo plano
  no cambia.
- **kTLS por el mismo BIO:** OpenSSL le da la llave con su ctrl de kTLS y el BIO la pone en el socket (solo para lo
  que se envía; lo que se recibe sigue en el proveedor), los mensajes de control salen con un cmsg, y los archivos con
  `sendfile ()` directo (sin `SSL_sendfile ()`).
- **La cola de WebSocket guarda lo cifrado** que el socket no tomó: el envío directo cifra todo y lo que queda cuenta
  en el tope de la cola.
- **El handshake de los cervers que no son web** corre en un thpool propio de su TLS (no en un thpool de recepción,
  que el modelo POLL no tiene), y el paquete de info sale después de él; el de web corre en el hilo del thpool que
  recibe. Un cerver web lleno cierra sin handshake.
- **La primera respuesta de OCSP** la pide el hilo de mantenimiento cuando arranca, con una deadline de 2^2 s: un
  responder caído nunca atrasa `cerver_start ()`.
- **Las pruebas** usan sockets reales en el mismo proceso en lugar de un par de BIOs (`test/tls/`), con los
  certificados hechos en cada corrida; el fuzzer alimenta el búfer de entrada de una conexión sin socket.
- **Lo que queda para la medición** (ninguna corrida de rendimiento en la sesión de la 2.1b-22): los handshakes por
  segundo, el req/s con TLS, el costo cero de lo plano y la recarga bajo carga.

##### 8.4.8.12 Lo que hizo F8b (2.1b-23)

El diseño de §8.4.8.9 sobre el motor de F8a (las decisiones se tomaron con el usuario al planear la beta):

- **El handshake en el loop,** no en el pool de F8a: el accept le da al socket su TLS sin el handshake
  (`cerver_tls_attach ()`), y la conexión lo corre en el estado `HTTP_CONNECTION_STATE_HANDSHAKE` con
  `tls_connection_handshake_advance ()`, que nunca espera: avanza con lo que el socket tiene, manda lo que escribió y
  pide `READ` o `WRITE` al poller, con la deadline del handshake del cerver en la rueda; el timer cuenta el
  `TIMEOUT`. Un cliente lento solo ocupa su lugar en el poller.
- **El poller no reporta lo que el TLS ya tiene** (los registros que trajo una lectura, los bytes descifrados que no
  cupieron): la lectura del loop repite su paso mientras el paso lo pida, en lugar de llamadas anidadas; una conexión
  que se conserva con bytes en su TLS no pasa a las inactivas, y un hilo del pool la devuelve a su loop. WebSocket
  lee mientras su transporte tenga algo, y su park nunca se duerme con algo en el TLS.
- **Las escrituras:** lo que escribe el loop va entero a la salida del TLS y sale con `EPOLLOUT`; el handler en el
  pool escribe con `poll ()`, como en THREADS. El `close_notify` del loop nunca espera
  (`tls_connection_close_now ()`), y con kTLS solo sale si la salida se vació, porque la alerta va directa al kernel.
- **Un cerver lleno con un loop** deja de aceptar en su límite de conexiones (como sin TLS): no hay un cierre sin
  handshake que hacer.
- **Las pruebas:** `test/bin/tls` corre `server.c`, `websocket.c` y `disconnect.c` en los dos modelos, con ráfagas de
  peticiones en registros seguidos (enteras y partidas) y WebSocket sin los parks del pool.
- **Lo que queda para la medición** (sin mediciones en la sesión de la 2.1b-23, por decisión del usuario): lo de
  §8.4.8.11, con TLS en el loop.

##### 8.4.8.13 El TLS de cada listener (2.1b-30)

- **Cada listener elige** (el usuario, 2026-12-21): usa el TLS de su cerver, que es el default, no usa ninguno
  (`cerver_listener_disable_tls ()`) o tiene el suyo (`cerver_listener_set_tls ()`), con sus certificados, su mTLS, su
  recarga y sus contadores. El código pregunta por la conexión, `cerver_connection_tls ()`, nunca por `cerver->tls`.
- **La reanudación no cruza listeners:** el contexto de cada uno escribe su `session id context`. Con las mismas llaves de
  tickets, el ticket de un listener sin mTLS abriría el que lo exige. El del cerver conserva el de siempre, para que sus
  tickets sigan sirviendo entre procesos.
- **El loop escucha en todos los listeners:** cada loop tiene un socket por listener, el lote de accepts es de cada uno y la
  pausa (sin fds o en el límite de conexiones) es de todos.
- **La redirección a https** (`http_cerver_set_https_redirect ()`) responde 308 antes de la ruta, la autenticación y el body, y
  cierra la conexión. El host es el de la configuración, nunca el `Host` de la petición, que controla el cliente. `health` y
  `ready` siguen respondiendo. En un listener con TLS es un error del arranque.
- **HSTS** (`http_cerver_set_hsts ()`) está apagado por default y solo va en lo que sale por TLS. `X-Forwarded-Proto` no
  cuenta: el proxy que termina TLS es el que lo agrega.
- **Lo que queda:** la redirección con varios hosts, y HSTS por listener o por grupo.

#### 8.4.9 F9 — HTTP/2

HTTP/2 (RFC 9113) con HPACK (RFC 7541) **escritos por cerver**, como WebSocket: frames, HPACK con el Huffman de la
RFC 7541 (Apéndice B), los streams y el control de flujo. Sin server push. También partido:

- **F9a (2.1b-26 y 2.1b-28): sobre hilos.** En la 2.1b-26 el servidor h2c (prior knowledge) y h2 (ALPN con F8a); en
  la 2.1b-28 WebSocket sobre h2 (RFC 8441) y un **cliente HTTP público** que habla HTTP/1.1 y HTTP/2.
- **F9b (2.1b-31 a 2.1b-33): en el loop.** Los frames los lee y escribe el loop; los streams van al pool. Sale en tres
  betas (§8.4.9.3).

##### 8.4.9.1 Los requisitos (las RFC)

| RFC | Qué exige | Cómo lo cumple cerver |
|---|---|---|
| 9113 §8.3 | El arranque: el preface del cliente, `SETTINGS` primero; h2 por ALPN, h2c **solo con prior knowledge** (el `Upgrade: h2c` de la RFC 7540 está obsoleto) | El preface se detecta en los primeros 24 bytes de una conexión sin TLS; con TLS, por ALPN `h2` |
| 9113 §8.4–§8.6 | Los 10 tipos de frame, el tamaño máximo (2^14 mínimo, configurable hasta 2^24 − 1), los flags, los tipos desconocidos se ignoran | `frame.c` de `http2/` con el mapa X de tipos y errores; parser incremental partido en cada byte, como WebSocket |
| 9113 §5.1 | La máquina de estados de un stream (idle, open, half-closed, closed, reserved) y los ids impares / pares crecientes | Tabla de estados probada transición por transición |
| 9113 §5.2, §6.9 | El control de flujo de la conexión y de cada stream (ventana inicial 65 535, `WINDOW_UPDATE`, el desborde de 2^31 − 1 es error) | Ventanas por stream y por conexión; el handler que envía espera ventana con su deadline |
| 9113 §5.4 | Los errores de conexión (`GOAWAY`) y de stream (`RST_STREAM`) con sus códigos | El mapa X de los 14 códigos |
| 9113 §5.5 | Las extensiones: frames y settings desconocidos se ignoran | Ídem |
| 9113 §6.5 | `SETTINGS` y su ACK, con timeout | El timeout de ACK cierra con `SETTINGS_TIMEOUT` |
| 9113 §6.7, §6.8 | `PING` con ACK y `GOAWAY` con el último stream procesado para un apagado ordenado | El drenado manda dos `GOAWAY` (2^31 − 1 y luego el último id) |
| 9113 §8.8 | La semántica: pseudo-cabeceras (`:method`, `:scheme`, `:authority`, `:path`, `:status`), nombres en minúsculas, sin cabeceras de conexión (`Connection`, `Keep-Alive`, `Transfer-Encoding`, `Upgrade`, `TE` salvo `trailers`), `Content-Length` contra los DATA, trailers, `CONNECT` | Validación estricta antes de crear la petición; un error es `PROTOCOL_ERROR` del stream |
| 9113 §9.2 | Las reglas de TLS | §8.4.8.1 |
| 9113 §10 | Las consideraciones de seguridad: límites de cabeceras, de streams, el abuso de frames baratos | §8.4.9.4 |
| 7541 | HPACK: la tabla estática, la dinámica (4096 por default, `SETTINGS_HEADER_TABLE_SIZE`), los enteros con prefijo, Huffman, los literales nunca indexados para valores sensibles | `hpack.c` probado con los ejemplos del Apéndice C; `Authorization` y `Cookie` cortas como never-indexed |
| 9218 | Las prioridades extensibles: la cabecera `Priority` y el frame `PRIORITY_UPDATE`; `SETTINGS_NO_RFC7540_PRIORITIES` = 1 | Se envía el setting; `urgency` / `incremental` ordenan los envíos de la conexión; los frames `PRIORITY` de la RFC 7540 se leen y se ignoran |
| 8441 | WebSocket sobre h2: `SETTINGS_ENABLE_CONNECT_PROTOCOL` = 1 y el CONNECT extendido con `:protocol: websocket` | El stream entra al mismo código de `http/websockets/` (`message.c`, el registro, los handlers del endpoint) |
| 8470 | `425 Too Early` con 0-RTT | §8.4.8.6 |

##### 8.4.9.2 La arquitectura (F9a, sobre hilos)

- **Archivos:** `src/cerver/http/http2/{frame,hpack,huffman,stream,connection,settings,priority,client}.c` y sus
  headers espejo (carpeta en plural no aplica: `http2` es el nombre del protocolo).
- **Un hilo por conexión h2** (el de la recepción de hoy, como el de WebSocket): lee frames, mantiene HPACK, la tabla de
  streams y las ventanas; cada stream con sus cabeceras completas (y su body, hasta `max_body` o en streaming) se
  convierte en un `HttpReceive` / `HttpRequest` y va al thpool como una petición de HTTP/1.1.
- **El handler no cambia:** `(const HttpReceive *, const HttpRequest *)`. Su respuesta pasa por
  `http_response_send_message ()`, que hoy compila los bytes de HTTP/1.1. **Prerrequisito (va en F1, §8.4.1):** la
  respuesta conserva el status y la lista de cabeceras estructurada, y se serializa por protocolo al enviar (HTTP/1.1
  como hoy, h2 con HPACK). Los streams de `stream.c` (chunked en 1.1) son DATA en h2; los trailers, un HEADERS final.
- **La escritura:** varios handlers escriben a la vez en la misma conexión; cada frame se escribe con el `send_mutex`
  de la conexión (como WebSocket), el handler espera ventana de control de flujo con su deadline, y el planificador de
  §8.4.9.1 (RFC 9218) reparte la ventana entre los streams listos.
- **Los límites por default** (potencias de 2): `SETTINGS_MAX_CONCURRENT_STREAMS` 2^7, `INITIAL_WINDOW_SIZE` 2^16 − 1
  (ampliable por endpoint con body grande), `MAX_FRAME_SIZE` 2^14, `MAX_HEADER_LIST_SIZE` igual al límite de cabeceras
  de HTTP/1.1, tabla HPACK 2^12.
- **WebSocket sobre h2:** un endpoint WebSocket acepta el CONNECT extendido; el stream se entrega al hilo de la
  conexión h2 (no hay un hilo por WebSocket dentro de una conexión h2): los frames de WebSocket van en DATA y usan el
  mismo `message.c`; los envíos desde otros hilos usan el `send_mutex` de la conexión h2.
- **El cliente HTTP público** (`HttpClient`, `include/cerver/http/client.h`): peticiones con URL, método, cabeceras y
  body; HTTP/1.1 (con llhttp en modo respuesta, como el cliente WebSocket) y HTTP/2 (por ALPN con TLS, o prior knowledge
  configurado); un pool de conexiones por destino (keep-alive en 1.1, multiplexado en h2); timeouts por petición;
  redirecciones opcionales; IPv4 / IPv6 con un connect por dirección. El cliente WebSocket puede usar h2 + RFC 8441.

##### 8.4.9.3 F9b, en el loop

F9b sale en tres betas: la primera quita la traducción a HTTP/1.1 de F9a, todavía sobre hilos (§8.4.9.8); la segunda
lleva los frames al loop; la tercera agrega las prioridades y el doble `GOAWAY`.

- El loop lee y escribe los frames de todas las conexiones h2 (sin un hilo por conexión); los streams van al pool del
  endpoint (F5); las respuestas del handler entran como frames a la cola de salida de la conexión (la de F6b) con el
  control de flujo aplicado por el loop.
- El mismo parser incremental de F9a, ahora alimentado por el búfer de lectura del loop.

##### 8.4.9.4 La seguridad (los ataques conocidos de HTTP/2)

| Ataque | Defensa (default) |
|---|---|
| Rapid reset (CVE-2023-44487): streams abiertos y cancelados con `RST_STREAM` | Cuenta de streams creados y reseteados por ventana de tiempo; superar 2^9 resets por 2^5 s cierra con `GOAWAY ENHANCE_YOUR_CALM`; el trabajo de un stream reseteado se cancela antes de despachar si aún no empezó |
| CONTINUATION flood | El tamaño acumulado de un bloque de cabeceras (HEADERS + CONTINUATION) contra `MAX_HEADER_LIST_SIZE` antes de decodificar; un número máximo de CONTINUATION por bloque |
| HPACK bomb | El tamaño decodificado se limita por la lista de cabeceras, no por los bytes recibidos; la tabla dinámica nunca crece sobre el setting propio |
| Settings / ping / priority flood | Límite de frames de control por segundo; los ACK pendientes acotados |
| Frames vacíos (DATA de 0 sin END_STREAM, CONTINUATION vacíos) | Cuenta por stream y por conexión; superar el límite es `ENHANCE_YOUR_CALM` |
| Ventanas en cero (slow read) | Deadline de envío por stream y por conexión: un cliente que no abre la ventana pierde el stream y luego la conexión |
| Demasiados streams | `MAX_CONCURRENT_STREAMS` y `REFUSED_STREAM` para los de más, sin crear la petición |

##### 8.4.9.5 Pruebas y gate

- **Unidades:** cada frame partido en cada byte; HPACK con los ejemplos del Apéndice C de la RFC 7541 (con y sin
  Huffman) y la tabla dinámica en sus límites; la máquina de estados de los streams; el control de flujo; la
  validación de §8.8 de la RFC 9113 (cada cabecera prohibida); las prioridades.
- **Conformidad:** **h2spec** contra el servidor (h2c y h2), todas las secciones de la RFC 9113 y la RFC 7541 sin fallas;
  el cliente contra nghttpx / nginx y contra un cerver.
- **Fuzz:** `test/fuzz/{http2,hpack}.c` (frames y bloques de cabeceras), con corpus de las capturas de los tests.
- **Interoperabilidad:** `curl --http2` y `--http2-prior-knowledge`, `h2load` para la carga, navegadores con TLS.
  Detrás de un proxy: un proxy con h2 hacia el upstream (nginx solo lo hace con `grpc_pass`; HAProxy con `proto h2`)
  y el caso común, el proxy termina h2 y habla HTTP/1.1 con cerver (F4, keep-alive).
- **Los ataques de §8.4.9.4** como tests: cada uno debe terminar en el `GOAWAY` o `RST_STREAM` esperado sin pasar los
  límites de memoria y de CPU del test.
- **WebSocket sobre h2:** los mismos tests de `test/bin/websockets` sobre un stream h2, y autobahn a través de un
  cliente h2 si la herramienta lo soporta (si no, el cliente de cerver por h2 contra el servidor de cerver).
- **Rendimiento:** req/s y asignaciones por petición en h2 (meta: las mismas que HTTP/1.1 con keep-alive) y por stream.
- **Gate:** el de §8.5 más h2spec en verde, el fuzz de 30 min por target nuevo y los tests de §8.4.9.4.

##### 8.4.9.6 Lo que hizo F9a, el servidor (2.1b-26)

El servidor de HTTP/2 sobre hilos, h2c con prior knowledge y h2 por ALPN, encendido por cerver con
`http_cerver_set_http2 ()`. Lo que cambió frente a §8.4.9.2:

- **Cada stream se traduce a HTTP/1.1** (el usuario, 2026-11-24): la petición de un stream se valida con las reglas
  de la RFC 9113 §8.8 y se escribe en memoria como una petición de HTTP/1.1 (`bridge.c`, `Http2RequestWriter`), que
  lee un `HttpReceive` normal con llhttp; los bytes de la respuesta de HTTP/1.1 que manda el handler se leen de
  vuelta (`Http2ResponseReader`, llhttp en modo respuesta) y salen como HEADERS y DATA. Ningún sitio de la respuesta
  se reescribió por protocolo: el receive lleva su stream (`HttpReceive::http2`) y solo cambian el envío, el archivo
  (lectura + DATA en lugar de `sendfile ()`), el `100 Continue` (no se manda) y el cierre de la conexión (no se
  cierra). **El receive con protocolo, sin traducción, va con F9b.**
- **Lo que esa forma deja fuera hasta F9b:** la petición se guarda entera antes de su handler, hasta
  `Http2Settings::max_request_size` (2^24; una mayor es un 413 de la conexión), también las subidas; los trailers de
  la petición se validan y no llegan al handler; el límite de body de un endpoint no aplica antes de guardarla.
- **Archivos:** `http2.{h,c}` (los ajustes, las stats y el encendido; no hay `settings.c`), `connection.c`,
  `bridge.{h,c}`, `frame`, `stream`, `hpack`, `huffman`, `headers` e `internal.h`. No hay `priority.c` ni
  `client.c`.
- **Un hilo por conexión** en `connection_threads`, que lee los frames, decodifica HPACK y lleva la tabla de streams
  y las ventanas; **las peticiones de una conexión esperan su turno en una cola propia** y solo la mitad de los
  hilos del thpool (uno al menos) atiende a una misma conexión, así que un cliente con muchos streams no le quita
  el pool a las demás; las que esperan cuentan contra `SETTINGS_MAX_CONCURRENT_STREAMS`.
- **La escritura:** el hilo del handler arma los frames de su respuesta y los manda con el write mutex del socket,
  en un solo `sendmsg ()` cuando la respuesta llega en una llamada (HEADERS + DATA, con el fin del stream en el
  último frame); espera la ventana de su cliente con el deadline de la respuesta, sin retener el socket.
- **La detección:** con TLS, el ALPN del handshake (`tls_connection_alpn_is ()`); sin TLS, los primeros bytes de la
  conexión se miran con `MSG_PEEK` antes de su primera petición. Un preface inválido sin TLS no se distingue de un
  HTTP/1.1 malo y se contesta 400: es la única falla de h2spec, la 3.5/2 sin TLS, y `test/http2/run.sh` la espera.
- **Los guardas:** EVENTS con HTTP/2 no arranca; `h2` en el ALPN propio sin encenderlo no arranca; con HTTP/2 y sin
  ALPN propio el cerver ofrece `h2,http/1.1`.
- **Los trailers de respuesta:** `http_response_stream_end_with_trailers ()`, después del último chunk en HTTP/1.1
  y como el bloque de cabeceras que cierra el stream en HTTP/2.
- **La cancelación del handler** (§25 #1 del backlog): `http_receive_is_client_gone ()` y
  `http_receive_get_client_state ()` contestan por el stream; su cliente se fue cuando lo reseteó o cuando su
  conexión terminó. Una petición reseteada mientras espera su turno no llega a su handler.
- **Las defensas de §8.4.9.4:** los resets (los del cliente y los que provoca) y los frames de control (PING,
  SETTINGS, PRIORITY, DATA y CONTINUATION vacíos) se cuentan por ventana de tiempo (`Http2Settings::abuse_window`,
  `max_resets`, `max_control_frames`) y pasarse cierra con `ENHANCE_YOUR_CALM`; un bloque de cabeceras se limita
  antes de decodificarlo y su lista decodificada contra `max_header_list_size` (431); el ACK de SETTINGS tiene su
  timeout; una ventana en cero termina con el deadline de envío del stream.
- **Las métricas:** `cerver_http2_*` (conexiones, streams, rechazados, reseteados, errores de stream y de conexión,
  abuso) en la ruta de métricas, y `http_cerver_get_http2_stats ()`.
- **Lo que no se hizo:** las prioridades de la RFC 9218 (se anuncia `SETTINGS_NO_RFC7540_PRIORITIES`; `PRIORITY` y
  `PRIORITY_UPDATE` se leen y se ignoran: con un hilo por stream no hay un planificador que reparta la ventana) y
  el doble `GOAWAY` del drenado (se manda uno, con el último stream que se tomó).
- **Las pruebas:** `test/bin/http2` (las capas, el puente y `server.c`, un cerver real con un cliente de frames
  crudos); `test/http2/run.sh` en `Dockerfile.http2` (h2spec en h2c y con TLS, curl, `h2load`, `nghttp` y las
  sondas de los límites); `examples/web/http2.c`; los fuzzers `hpack` y `http2`.

##### 8.4.9.7 Lo que hizo F9a, WebSocket sobre h2 y el cliente (2.1b-28)

La segunda parte de F9a, con la forma B de la 2.1b-26:

- **WebSocket sobre h2 (RFC 8441):** el cerver anuncia `SETTINGS_ENABLE_CONNECT_PROTOCOL`; el CONNECT extendido con
  `:protocol websocket` se escribe como el `GET` del upgrade de HTTP/1.1 que valida `core/upgrade.c` (con una
  `Sec-WebSocket-Key` propia, nunca la del cliente) y el 101 del handler sale como un 200 sin el fin del stream
  (`http2_request_writer_is_tunnel ()`, `http2_response_reader_set_tunnel ()`). El stream no termina con su handler:
  el hilo del pool crea su WebSocket (`http_web_socket_tunnel_start ()`, sin hilo ni loop propios) y el hilo de la
  conexión le pasa los DATA del stream, corre sus timers en su tick y lo termina; un RST_STREAM, el fin de la conexión
  o el fin del WebSocket terminan solo el stream. Su transporte (`http2_tunnel_transport`) no espera la ventana: toma
  lo que dan las ventanas en ese momento y la cola del WebSocket guarda el resto hasta un WINDOW_UPDATE, porque los
  métodos del WebSocket corren en el hilo que lee esos WINDOW_UPDATE.
- **El cliente de peticiones** (`http/clients/`, `HttpRequestClient*`): HTTP/1.1 con el lector de respuestas del
  puente (`Http2ResponseReader`, sin moverlo), HTTP/2 por ALPN con TLS o por prior knowledge sin TLS (el lado del
  cliente es propio, `clients/stream.c`, una petición en vuelo por conexión), un pool de conexiones por destino, los
  timeouts del connect y de la petición, las redirecciones (sin las credenciales a otro destino) y un límite del
  cuerpo de la respuesta. El parser de URL absolutas es público (`requests/url.c`, `HttpUrl`) y lo usa también el
  cliente WebSocket.
- **El cliente WebSocket sobre h2** (`http_web_socket_client_set_http2 ()`, `websockets/tunnel.c`): el WebSocket es el
  primer stream de su conexión; su transporte lee los frames de la conexión y escribe DATA hasta donde dan las
  ventanas, y el nuevo método `can_write` del transporte hace que su hilo espere el WINDOW_UPDATE de una lectura en
  lugar de un socket que se puede escribir.
- **Lo que dejó la 2.1b-26 (backlog §51):** un bloque de cabeceras mayor que la lista es un 431 y la conexión sigue
  (el abuso empieza en cuatro veces la lista con un frame); una petición que espera su turno más que el timeout de
  una petición se rechaza con REFUSED_STREAM; el fuzzer del puente (`test/fuzz/bridge.c`: llhttp parsea cada petición
  que el puente toma entera), los de la respuesta y de la URL, y los mutantes de `connection.c`, `bridge.c` y
  `headers.c`.
- **Lo que encontraron los fuzzers y los servidores de verdad:** el puente dejaba pasar a HTTP/1.1 bytes que su parser
  rechaza (un `:path` con bytes fuera del ASCII visible, controles en un valor) y el lector daba cuerpo a una
  respuesta interina o con un status menor que 100; el cliente tomaba como error el RST_STREAM sin error que manda un
  servidor que contestó antes del cuerpo (RFC 9113 §8.1), y volvía a usar una conexión que el servidor cerró mientras
  esperaba en el pool (el close_notify de TLS, el GOAWAY de HTTP/2). Las pruebas del cliente contra nginx y nghttpx
  quedaron fuera del repositorio. De 37 mutantes de los túneles, el puente y la cola, las pruebas de antes mataban 21
  y las nuevas 11; los 5 que viven son equivalentes. El `:protocol` de un CONNECT extendido se compara sin mayúsculas
  (RFC 9110 §7.8), y `test/faults/` prueba el encoder de HPACK sin memoria en una conexión de verdad
  (`faults_watch_start_any_thread ()`).
- **Lo que no se hizo:** el cliente HTTP/2 con varios streams en vuelo sobre una conexión, el reintento de una
  petición idempotente cuando una conexión del pool falla antes de la respuesta, los métodos de los WebSockets de
  los streams en el pool, el doble `GOAWAY` y las prioridades de la RFC 9218 (F9b).
- **Las pruebas:** `test/bin/http2` con los WebSockets de los streams, `test/bin/clients` (la URL, el cliente contra
  un cerver en claro y con TLS, el cliente WebSocket sobre h2), `examples/web/fetch.c` y `/ws/echo` en
  `examples/web/http2.c`.

##### 8.4.9.8 Lo que hizo F9b-1, HTTP/2 sin el puente (2.1b-31)

La primera de las tres betas de F9b: el receive y la respuesta tienen protocolo y `bridge.{h,c}` sale, todavía
sobre hilos. Las otras dos llevan el transporte al loop y agregan las prioridades y el doble `GOAWAY`.

- **La entrada:** `http2/request.{h,c}` valida los campos de un bloque (RFC 9113 §8.8) y llena el `HttpRequest` desde
  HPACK, sin escribir texto de HTTP/1.1. El núcleo de despacho no lee el parser: lee `HttpReceive::message`
  (`HttpReceiveMessage`), que llenan las callbacks de llhttp o la entrada de h2, y sus funciones de veredicto no
  envían (`HttpReceiveVerdict`), para que las use el hilo de una conexión de h2.
- **La salida:** una respuesta sale de su status y sus listas de headers por `http2_stream_send_head ()`,
  `_send_data ()`, `_send_trailers ()` y `_send_file ()`, detrás de una tabla (`Http2Transport`) que la beta que
  sigue implementa sobre el loop. Una cabecera que el handler escribió como bytes se parsea por líneas solo en h2.
- **El límite del body es el del endpoint**, conocido con la cabeza de la petición; `Http2Settings::max_request_size`
  sale. Un body en memoria sobre h2 toma 2^24 bytes como máximo, hasta que exista un límite propio de lo que se guarda.
- **El body por partes** (`http_endpoint_set_body_streaming ()`, `http_request_body_read ()`): el handler corre con
  la cabeza y lee mientras llega, en h2 y en HTTP/1.1 sobre hilos; la ventana del stream regresa con lo que lee. En
  un event loop HTTP/1.1 conserva el body en memoria. Sin plazo total: el plazo de la petición es el de cada lectura.
- **Los trailers de la petición llegan al handler** en los dos protocolos, y `http_request_get_protocol_version ()`
  y `http_request_get_scheme ()` dicen por dónde llegó.
- **El paro:** cuando vence el drenado del cerver, el handler que espera un body o la ventana de su stream deja de
  esperar (`ECANCELED`), en tramos de 256 ms; antes sobrevivía al drenado hasta el plazo de la petición.
- **El lector de respuestas de HTTP/1.1 del cliente** pasó a `clients/reader.{h,c}`, interno, con sus pruebas y su
  fuzzer (`response`).
- **Lo que encontraron las pruebas y la auditoría antes de publicar:** un uso de memoria liberada al enviar un
  archivo cuyo stream se cancela entre dos frames; los trailers que se agregaban a la lista que su handler ya leía;
  una respuesta 304 de un body por partes sin leer que conservaba la conexión de HTTP/1.1, con el body leído como la
  petición siguiente (no existe en ninguna versión publicada: se corrió contra la 2.1b-27); una respuesta cortada
  que terminaba como completa; un archivo de 0 bytes; el socket retenido durante todo un archivo; un status fuera
  de rango que cerraba la conexión; y la tabla de HPACK del decoder, que no tomaba `header_table_size`.
- **Lo que no se hizo:** el transporte en el loop y el body por partes de HTTP/1.1 en un event loop (la beta que
  sigue), las prioridades de la RFC 9218 y el doble `GOAWAY`, un límite propio del body en memoria, y un plazo total
  o una tasa mínima, opcionales, para el body por partes. Multipart sobre h2 sigue en memoria.
- **Las pruebas:** `test/bin/http2` (la entrada, el body por partes en los dos protocolos, los cortes de cada tipo de
  respuesta por RST_STREAM, cierre y paro, el drenado, las cabezas iguales en los dos protocolos), `test/bin/clients`
  (el lector), h2spec y Autobahn sobre h2 con un relay (`test/autobahn/relay.py`), iguales caso por caso a los del
  puente, y el fuzzer `stream` (`test/fuzz/stream.c`: la petición de un stream, llamada como la llama su conexión),
  que reemplaza al del puente.

##### 8.4.9.9 Lo que hizo F9b en el loop (2.1b-32)

Un cerver con `CERVER_HANDLER_TYPE_EVENTS` sirve HTTP/2 sin un hilo por conexión. Lo que quedó de §8.4.9.3:

- **Solo el loop toca el socket:** lee, escribe, cierra y lleva los plazos (`http2/loop.c`). El hilo de un handler deja
  sus bytes en la cola de su stream y avisa; los avisos de una conexión se juntan. Un mutex por conexión protege los
  streams, las ventanas, el encoder de HPACK y las colas.
- **Lo común a los dos modelos** se queda en `http2/connection.c`: frames, estados, defensas, ventanas y la petición. Lo
  que cambia es una tabla de funciones (`Http2Transport`): con hilos escribe al socket, con el loop a la cola.
- **La salida** (`http2/queue.c`): los frames de control y los bloques de HPACK ya codificados van en orden; los datos
  de cada stream esperan sin marco y el loop los convierte en DATA, por turnos, cuando hay ventana. El handler solo
  espera al pasar de `max_stream_output` (2^18) o de `max_output` (2^20). Un stream que no avanza en el tiempo de
  envío recibe `RST_STREAM`, también cuando su handler ya terminó.
- **El pool:** cada petición corre en el pool de su endpoint; una conexión usa a la vez la mitad de sus hilos. Con el
  pool lleno la petición espera en el loop y luego es un 503, como en HTTP/1.1.
- **La memoria de las peticiones** tiene un tope por conexión en los dos modelos, `max_buffered_size` (2^25). Sobre
  él solo la petición incompleta más antigua recibe ventana: ninguna se rechaza por las demás, aunque su
  `request_timeout` sigue corriendo. Es también el tope de un body que se guarda en memoria.
- **Una conexión sin peticiones** se cierra con `GOAWAY` al vencer `keep_alive_timeout`, y antes si el cerver está en
  su límite de conexiones y llega otra.
- **Los WebSockets sobre un stream** siguen solo en los hilos: el loop no los anuncia y contesta 501. Van, con el doble
  `GOAWAY` y las prioridades de la RFC 9218, en la 2.1b-33.
- **Lo que retiene un hilo:** un handler que pasa de esos topes con un cliente lento (un archivo grande) y una
  autenticación remota (`http_auth_request ()`), que en HTTP/1.1 espera en el loop y en HTTP/2 no.

##### 8.4.9.10 Lo que hizo F9b, las prioridades, el apagado y WebSocket en el loop (2.1b-33)

- **Las prioridades (RFC 9218):** `http2/priority.c` lee y escribe el campo y `http2/scheduler.c` elige el siguiente
  stream, sin locks ni sockets. La urgencia es estricta; dentro de una, el primer stream que no es incremental se
  alterna con los incrementales, para que una respuesta sin fin no deje a los demás sin turno. Los dos modelos usan el
  mismo planificador. El loop da un frame por turno; un hilo manda hasta 32 KiB en el suyo, y al terminar despierta
  solo al del siguiente stream: con un frame y todos despiertos, ocho archivos a la vez iban a la mitad.
  Cede el turno después de escribir, y un archivo de hasta 32 KiB sale con su encabezado, en una sola escritura.
- **De quién es la prioridad:** de la respuesta (`http_response_set_priority ()` o su header `priority`), luego de la
  ruta (`http_endpoint_set_priority ()`, `http_group_set_priority ()`) y luego del cliente. Mientras un cliente no
  manda ninguna señal, sus streams se turnan. La urgencia también ordena las peticiones que esperan en el pool.
- **El doble `GOAWAY`:** el primero con 2^31 − 1 y un `PING`; el último con el ACK o al vencer
  `Http2Settings::goaway_timeout`. Los streams que llegan entre los dos se atienden. Al vencer el drenado se corta lo
  que sigue abierto.
- **El aviso de obsoleto de THREADS (§8.4.10)** vuelve para los cerver con HTTP/2: el loop ya sirve todo lo que usan.
- **WebSocket sobre h2 en el loop:** la misma interfaz que en los hilos, con un transporte propio del loop; los callbacks
  corren en el pool, y en el loop solo con `loop_callbacks` o cuando el loop ya se detiene.
- **Lo que no se hizo:** reiniciar el orden de los frames que ya están en la salida cuando cambia una prioridad.

##### 8.4.9.11 El body por partes de HTTP/1.1 en el loop (2.1b-34)

- **La misma API que en los hilos** (`http_endpoint_set_body_streaming ()`): el loop lee la cabeza, y el hilo del pool
  que corre el handler lee el body de la conexión, como ya hacía al seguir una conexión keep-alive. El loop no lee la
  conexión mientras tanto.
- **Lo que llegó con la cabeza** y lo que sobra del body (la petición siguiente) pasan por `HttpConnection::pending`.
- **Un handler que no lee su body hasta el fin** cierra la conexión después de su respuesta; el loop descarta por un
  tiempo lo que el cliente todavía manda, para que reciba la respuesta y no un reset.
- **La autenticación** (propia, y la remota que espera en el loop) corre antes del handler, como con el body en memoria.
- **Lo que retiene un hilo:** el handler, mientras su cliente manda. Las subidas lentas van en un pool propio.

##### 8.4.9.12 Rutas, archivos, cliente y autenticación (2.1b-35)

Sin funciones nuevas, salvo un ajuste del cliente. El detalle de lo que cambia para el código está en
`incompatibilities.md`.

- **Las rutas deciden antes que los archivos de los static paths:** un archivo no se entrega cuando una ruta del
  listener cubre su ruta, la de la url o la real, con un endpoint del método de la petición.
- **Los archivos que se reciben después de su paquete:** cada espera por sus siguientes bytes dura unos timeouts del
  socket, también en un cerver que hace poll; el que falla con bytes por llegar termina su conexión.
- **El cliente HTTP:** un body que termina con su conexión solo está completo si el servidor la terminó en orden; con
  TLS, con su close_notify, salvo que el cliente lo tolere (`http_request_client_set_unclean_close ()`).
- **La autenticación remota:** un handler que deja una consulta esperando regresa `HTTP_AUTHENTICATION_PENDING`.
- **Sin memoria:** una petición sin su url, su query o un header conocido se responde con 500, y una conexión sin
  todo lo que su TLS necesita no se crea.
- **El redirect del slash final** lleva la url completa en su `Location`.

#### 8.4.10 Deprecación (2.1)

- `http_route_*`, la capa de compatibilidad y THREADS para web registran un warning de obsoleto.
- Se quitan en una 2.x posterior, cuando las aplicaciones registren con grupos y corran en EVENTS.
- **Lo que hizo la 2.1b-29:** un cerver web avisa una vez cada vez que arranca (`http_cerver_init ()`), no una vez por
  ruta, con `cerver_log_warning ()`:
  - con cuántas rutas registró con la API de rutas de la 2.0 (`http_cerver_route_register ()`), y que van en grupos;
  - si maneja sus clientes con `CERVER_HANDLER_TYPE_THREADS`, y que el sustituto es EVENTS. **Un cerver con HTTP/2 no
    recibe este aviso,** porque los WebSockets sobre h2 necesitan los hilos hasta la 2.1b-33; el aviso vuelve con ella.

  `http_route_create ()` y `http_cerver_route_register ()` tienen su `@deprecated`, sin el atributo de compilación:
  con `WERROR=1` rompería los tests, los ejemplos y pycerver, que todavía los usan. La documentación de THREADS está
  en el core compartido (`core/types.h`) y espera una 1.9.x.
- Una firma nueva del handler (un contexto único) sería aditiva: otro tipo de handler, sin romper el actual.

#### 8.4.11 La integración: `nightly` → `http` → 2.1

**Hecha con el Release 2.1.** La unión conserva el árbol de `nightly`, con `http` como primer padre. Antes se comprobó,
commit por commit, que cada arreglo de `http` desde la 2.0b-70 está en `nightly`, y las suites de la 2.0 corrieron
contra la biblioteca unida. **El criterio 3 sigue abierto:** EVENTS no ha corrido días con aplicaciones reales, y por eso
es opcional y está apagado por default. `http-2.0` conserva la 2.0.x solo para arreglos graves y de seguridad.

**Los criterios:**

1. 2.0 publicada en `master`;
2. F0–F5 publicadas como betas y en verde con el gate de `nightly`;
3. aplicaciones reales con EVENTS el tiempo acordado, sin regresiones contra THREADS;
4. el estrés comparado contra el de THREADS.

**El merge:**

1. `nightly` → `http`, con los archivos de versión y el roadmap resueltos a mano: este roadmap se integra al de `http`
   como la línea 2.1. Sin merges intermedios (§8.4), antes se comprueba que cada arreglo de `http` desde la 2.0b-70
   está portado;
2. el `.gitattributes` vuelve a su forma de `http` en ese commit;
3. `http-beta` continúa la numeración (2.1b-N+1), sin release candidates: cada línea publica solo betas;
4. el PR `http` → `master` publica la 2.1 (un release nunca sale de la beta).

Las fases que sigan en `nightly` forman la 2.2 (`nightly-beta` → 2.2b-N).

#### 8.4.12 Los arreglos de la revisión de la 2.1b-10 (2.1b-12 y 2.1b-13)

Una revisión de solo lectura de lo que llevaba `nightly` en la 2.1b-10 (el parser, WebSocket en el servidor y en el
cliente, los tests y el CI, la API y los símbolos) encontró defectos propios de esta línea y otros heredados de `http`.
Se arreglan en dos betas antes del event loop, cada arreglo con un test que falla sin él.

**Los arreglos de `http` se portan a mano, sin merge.** La 2.0b-71 y la 2.0b-72 son las betas de `http` con los
arreglos heredados; aquí se aplican archivo por archivo, porque el código ya es otro (llhttp, la lista de cabeceras).
El merge de `http` que se esperaba al empezar F3 ya no se hace: desde la 2.1b-15 la línea no mergea `http` (§8.4), y
esos cambios ya están aquí.

##### 2.1b-12 — implementado

- **De la 2.0b-71:** `Range` con un parser propio (el rango de los últimos bytes y los valores sin números se
  ignoran; llegaban a `atol (NULL)`); el query y los valores de un formulario se parten en `&` y `=` antes de
  decodificar cada pieza; los fuzzers se detienen en el primer comportamiento indefinido de UBSan; el cliente de
  prueba `web/api` codifica cada valor de su formulario, no el body entero.
- **El stream de WebSocket que no empieza.** `http_web_socket_send_begin ()` regresaba 1 con `message_mutex` tomado
  cuando la conexión ya cerraba: el siguiente envío del hilo no regresaba nunca. Ahora un stream que no empieza no
  retiene nada, y una pieza que la conexión no tomó porque está cerrando es un error del envío que no la aborta.
- **El tiempo de un envío** empieza cuando el mensaje se puede escribir, no antes de esperar a los otros mensajes.
- **Los contadores:** los bytes de un mensaje que se manda en piezas y los de cada fragmento que se recibe.
- **El cliente:** una URL con espacios o caracteres de control se rechaza (escribía otras líneas en la petición); los
  subprotocolos son tokens y una lista rechazada no cambia nada (una entrada `NULL` dejaba un hueco).
- **Los símbolos internos:** la API de llhttp (`parser/api.h`, y todos los objetos de `parser/` con
  `-fvisibility=hidden`), las funciones internas de WebSocket (`websocket.h`, `registry.h`), los
  `http_web_socket_settings_*` y `http_response_send_pieces_status ()` son `CERVER_HIDDEN`: `libcerver.so` exporta
  153 símbolos menos y ninguno de llhttp.
- **Menores:** el example de WebSocket acota el largo de lo que manda; tres programas liberan un cerver que no
  arrancó con `cerver_teardown ()`; `autobahn-reports/` ignorado por git y por Docker.
- **El benchmark de mensajes** mide del primer mensaje al último eco, sin el tiempo de abrir y cerrar las
  conexiones, con un millón de mensajes y comprobando el eco entero; medía una corrida de ~20 ms.

##### 2.1b-13 — implementado

- **De la 2.0b-72:** los trailers y las extensiones de chunk cuentan contra `max_header_size` y cada trailer contra
  `max_headers`; los espacios finales del valor de una cabecera no son del valor; una cabecera repetida ya no
  recopia su valor unido en cada repetición; un target en forma absoluta se rutea por su path y el fragmento no es
  parte de la ruta; `http_cerver_set_max_custom_header_size ()` (8 KiB por default, eran 512 bytes fijos); el default
  de `request_timeout` en 300 s; el rango de los últimos bytes (`HTTP_RANGE_TYPE_SUFFIX`); `performance.sh` falla
  cuando el servidor o la carga fallan y cuenta sin redondear; los objetos de los tests, examples y benchmarks
  dependen de sus headers; el fuzz largo es un job por target.
- **El parser:** solo se sirven `HTTP/1.0` y `HTTP/1.1` (`on_protocol` y `on_version_complete`: 400 para RTSP e ICE,
  505 para otra versión); un `Transfer-Encoding` que no termina en `chunked` y un NUL en el valor de una cabecera son
  400 también con sus flags lenient (con ellos la petición no se contestaba nunca, y el valor se cortaba para quien
  lo comparaba).
- **permessage-deflate:** el mensaje vacío después de otro es un `0x00`; un mensaje que termina dentro de un bloque
  se rechaza (después de la cola el inflater tiene que quedar entre dos bloques); un bloque con BFINAL no termina el
  mensaje ni el contexto (`inflateResetKeep ()` conserva la ventana): el ejemplo de RFC 7692 sección 7.2.3.4; un
  mensaje de más de `UINT_MAX` bytes va sin comprimir; un fallo del descompresor es un 1011.
- **Los frames y el handshake:** una longitud que no es la codificación mínima falla con 1002; el fin de un frame
  cuyo último pedazo detuvo al parser no espera los bytes del siguiente; la llave solo en su forma canónica; sin
  accept no hay 101.
- **WebSocket en el servidor:** un mensaje que pierde la carrera con un close no es un fallo; el timeout de un envío
  se resuelve después de revisar el estado (una conexión retenida después de su cerver); la fecha límite del cierre
  bajo su mutex; la conexión que no consigue su hilo se cierra bajo `send_mutex`; el cierre con `SHUT_WR` y un
  drenado acotado.
- **El cliente:** `delete` y `wait` desde un método del propio cliente ya no se cuelgan ni liberan lo que su hilo usa;
  un intento se cancela (los `poll` del connect y del handshake vigilan el despertar) y sigue tras `EINTR`; el backoff
  saturado y sin pasar su máximo; una conexión que no duró cuenta como fallo; una URL rechazada no cambia al cliente;
  un close inválido no apaga la reconexión; las cabeceras del handshake no se pueden agregar otra vez; el connect
  síncrono sin hilo y los primeros frames sin memoria se reportan.
- **La API de WebSocket** (cada cambio en `incompatibilities.md`): los structs opacos
  (`src/cerver/http/websockets/internal.h`, que no se instala), `HttpWebSocketStats` con
  `http_cerver_web_socket_get_stats ()` y `http_web_socket_get_stats ()`, el sufijo `_milliseconds` en los 15 setters
  de timeouts, `http_web_socket_upgrade_add_header ()` para las cabeceras del 101, `http_web_socket_get_query ()`, y
  el contrato de los métodos de una conexión: serializados por conexión, sin hilo garantizado.
- **La deuda de F1:** el gzip y el 304 eligen sus cabeceras en la lista de la respuesta (`HttpResponseFilter`); los
  bytes de una cabecera solo se leen cuando se puso como bytes. Lo que HTTP/2 necesita para no depender de la forma
  de HTTP/1.1.
- **Cobertura y CI:** las decisiones de `on_upgrade` y los lugares que cada rechazo devuelve; la herencia de los
  settings por grupo; `on_ping` y `on_pong`; las salas; el teardown con clientes que no contestan; la reconexión del
  cliente; los payloads del test concurrente; el fuzzer `frame` con las configuraciones de deflate; el verificador de
  autobahn con sus 517 casos; los benchmarks que comprueban lo que miden y se compilan en el CI; `ZLIB=1` en g++,
  clang, valgrind y los sanitizers; los timeouts cortos escalados bajo valgrind y los sanitizers.

**Queda para después** (anotado, no entra antes del loop): el backpressure de los envíos (con F6b); `on_fragment`
que se detiene dentro de un mensaje comprimido; el búfer del mensaje que no se encoge; el cliente que ofrece
`client_max_window_bits` y no acepta 8; los ids de las conexiones y su búsqueda; el rediseño de los streams.

#### 8.4.13 Los arreglos de la auditoría de las otras líneas (2.1b-18)

**Implementado en la 2.1b-18.** La revisión completa del código que hicieron `labs` y `core` al documentarlo
(la 3.0b-3 y la 1.9b-1) dejó un backlog que se arregló primero en las otras líneas: el core en la 1.9b-2 de `core`,
HTTP en la 2.0b-75 de `http` y lo de WebSocket en la 3.0b-4 de `labs`. Aquí se porta a mano, sin merges:

- **Los archivos del core que esta línea no había cambiado se copian de la 1.9b-2,** como en las otras líneas desde la
  2.1b-14; los que F3–F5 cambiaron (`core/{cerver,start,end}.c`, `core/internal.h`, `core/cerver.h`,
  `handler/handler.{h,c}`, `threads/thpool.c`, el `makefile`) reciben el cambio a mano, cada uno comparado con un
  merge de tres vías contra la 3.0b-4 de `labs`, que parte del mismo código.
- **`handler/internal.h` es uno solo:** las referencias de los argumentos de las acciones (`CerverActionArgs`) de la
  1.9b-2 y el fd de reserva del accept de F3.
- **El stop es el `stop_pipe` de la 1.9b-2 también aquí:** el hilo de `cerver_start ()` con EVENTS espera en su extremo
  de lectura en lugar del eventfd `stop_fd`; `stop_mutex` y `stop_cond` ya no existen. El handler de una señal puede
  detener el cerver sin tomar un candado (antes se bloqueaba si interrumpía a un hilo dormido con el mutex).
- **HTTP y WebSocket:** el video con RFC 9110, los custom data que liberan el anterior, el pool de las respuestas sin
  un cerver HTTP, el header NULL de `http_response_compile ()`, `http_request_set_dirname ()`, los pares y los
  atributos sin memoria, el aviso MIT de multipart-parser-c y el dueño del stream de WebSocket.
- **Las herramientas:** `test/faults/core.c` y `test/faults/http.c` con los de WebSocket, los analizadores
  (`test/analyze.sh`, `test/suppressions.txt`, el job `analyzers`) y el `override` del proveedor de la
  criptografía en el `makefile` (un `DEFINES` de la línea de comandos ya no lo pierde).

### 8.5 Plan de tests y el gate de `nightly`

**El gate de `nightly` es el de `http` más:**

- **El de `http`:** gcc con los 4 TYPEs, g++, unit con ASan + UBSan, TSan y valgrind, los pares de integración × 4
  variantes, el fuzz y `test/performance.sh`.
- **El flaky hunter:** 200 repeticiones (`test/repeat.sh`) de las suites que tocan el loop, también en TSan.
- **Fuzz:** ≥ 30 min por target (el de `http` es de 30 s), con el target de varias peticiones por conexión
  (`pipeline`, desde F1).
- **Los pares web** en THREADS **y** en EVENTS (`test/web/*.c` toman el modelo de una variable de entorno). curl
  reutiliza la conexión cuando no hay close.
- **`test/http/server.c`:** sus tests (408, slowloris, idle, slow body, request y send timeout, overload
  `reject` / `wait`, drain, EINTR, sin fds, dos cervers…) parametrizados en los dos modelos. Son la suite de
  aceptación del loop.
- **`test/events/{poller,wheel}.c`** (`test/bin/events`): el poller y la rueda. El traspaso, la cola de completados
  y las estacionadas se prueban con el loop en `test/http/receive.c` (un despachador en línea o manual) y con el
  servidor en `test/http/server.c`.
- **`test/http/keepalive.c` (nuevo):**
  - N peticiones por conexión;
  - pipelining en orden;
  - 1.0 con keep-alive;
  - close del cliente;
  - el máximo de peticiones;
  - idle con FIN;
  - respuesta sin delimitar → close;
  - sin respuesta → 500;
  - el estado limpio entre peticiones (params, custom data, directorios de multipart distintos);
  - auth que rechaza antes del body;
  - `wait` estacionando sin ocupar hilos;
  - `reject` 503;
  - `wait_timeout`;
  - aislamiento de pools (uno lento lleno, el default responde);
  - el health con todo saturado;
  - el drenado con conexiones ociosas y en vuelo.
- **`test/http/receive.c`** alimentado por el loop, partido en cada byte.
- **`test/nginx/`** con keep-alive real y reinicios del servidor bajo carga: 0 resets, 0 502 y el reuso medido con
  `ss`.
- **`benchmarks/load.c`** con modo keep-alive y umbrales nuevos en `performance.sh`. La meta es no pasar de las
  asignaciones de hoy (GET 1, POST JSON 19) con keep-alive, y medir keep-alive contra close por petición.
- **F2:** las diferencias de llhttp documentadas caso por caso (§8.4.2), y la matriz completa de `test/http/disconnect.c`
  con los mismos contadores por etapa.
- **F6a y F6b:** autobahn-testsuite (fuzzingclient), frames partidos en cada byte, envío desde otros hilos con TSan, detrás
  de nginx.
- **Un soak de 4 h** con una aplicación real, sin crecer memoria ni fds (§8.6).

`scheduled.yml` corre las versiones largas (TSan, el flaky hunter, el fuzz de 30 min por target, performance y
nginx); hasta que `master` tenga su despachador (§8.7), se lanza a mano.

### 8.6 Validación con aplicaciones reales

Cada fase se valida, además del gate, con aplicaciones reales en un entorno de pruebas, fuera de este repositorio:
THREADS contra EVENTS sobre la misma imagen. La evidencia (estrés, `ListenOverflows`, `TCPAbortOnData`, `TIME_WAIT`,
el healthcheck durante la saturación, el drenado al detener) se guarda fuera del repositorio. `nightly` no se usa en
producción.

### 8.7 Los workflows

- **`pre-release.yml` y `beta.yml`** corren en cualquier `'*beta'`. El nombre y la imagen salen de la rama:
  - siempre `ermiry/cerver:<version.txt>`;
  - el tag móvil por línea: `:beta` desde `http-beta`, `:nightly-beta` desde `nightly-beta`, `:core-beta` desde
    `beta`;
  - los nombres son «HTTP Beta», «Nightly Beta» y «Beta».

  Cada rama lleva sus workflows (el push usa los del commit empujado), así que `nightly-beta` no pisa nada de
  `http-beta`.
- **`build.yml`:** en un push a `nightly` construye `ermiry/cerver:nightly` y `:nightly-YYYYMMDD`. Como el resto de
  los workflows, construye sin publicar.
- **`scheduled.yml`, con un despachador en `master`.** Un cron solo corre desde la rama default (`master`) y hace
  checkout de ella. Por eso:
  - cada rama (`core`, `http`, `nightly`) define su gate largo en su `scheduled.yml` (`workflow_dispatch`);
  - en `master`, `scheduled.yml` es el cron que los lanza:

  ```yaml
  # master: .github/workflows/scheduled.yml
  on:
    schedule:
      - cron: '0 3 * * *'
    workflow_dispatch:
  permissions:
    actions: write
  jobs:
    dispatch:
      runs-on: ubuntu-latest
      strategy:
        matrix:
          ref: [core, http, nightly]
      steps:
        - run: gh workflow run scheduled.yml --repo "${{ github.repository }}" --ref "${{ matrix.ref }}"
          env:
            GH_TOKEN: ${{ secrets.GITHUB_TOKEN }}
  ```

### 8.8 Beneficios y riesgos

| Aspecto | Hoy (THREADS) | EVENTS (2.1) |
|---|---|---|
| Qué ocupa un hilo | toda la conexión: cabeceras, body lento, auth y handler | la auth custom y el handler (desde F7, solo el handler) |
| Conexiones simultáneas | ≈ hilos + cola | 2^14; una ociosa o lenta cuesta una `HttpConnection` + arena |
| Saturación con `wait` | el accept se bloquea y el backlog se desborda (`ListenOverflows`) | estacionadas en el loop, con timeout y 503 explícitos; el accept nunca se detiene |
| Rutas lentas vs rápidas | comparten slots | pools nombrados aislados |
| Healthcheck | mide si hay un hilo libre: `unhealthy` bajo carga | liveness desde el loop + readiness por saturación |
| Conexiones TCP | una nueva por salto y por petición | reutilizadas: sin handshake, sin `TIME_WAIT` acumulado, menos accepts |
| Asignaciones por GET | 1 (8 en la 2.0b-60) | 1, también con keep-alive |
| Slowloris / clientes lentos | un hilo hasta 16 s | un timer |
| Handler sin respuesta | 500 + close (desde la 2.0b-61) | igual |
| WebSocket | 501 hasta F6a; desde F6a, un hilo propio por conexión, con tope | una conexión más del loop (F6b) |
| Observabilidad | stats por endpoint | + pools, cola, espera, conexiones y reusos |

**Sin cambio esperado:** el CPU de los handlers. El ahorro de latencia por salto es ~0.1–0.3 ms en LAN. En C puro,
keep-alive debería multiplicar los req/s de respuestas pequeñas; se mide en `benchmarks/load.c`, no se promete.

**Riesgos:**

- **La carrera de cierre en keep-alive:** la regla de §8.4.4, y la suite nginx con reinicios.
- **El traspaso loop ↔ pool:** TSan y el flaky hunter de 200 repeticiones en cada fase.
- **Estado que se filtra entre peticiones:** cabeceras, `custom_data` o directorios de una petición en la siguiente.
  Lo cubren `keepalive.c` y el fuzz multi-petición.
- **llhttp más estricto:** las diferencias se documentan en F2.
- **Los arreglos de `http` que no llegan a `nightly`:** ya no hay merges (§8.4), así que cada beta de `http` se revisa
  y lo que aplica se porta a mano en la beta de `nightly` que siga, con su test.

### 8.9 Convenciones

- Las de `CLAUDE.md` (estilo, constantes con nombre, ramas cortas, nombres de una palabra, versión y `CHANGELOG.md`).
- Los defaults nuevos son potencias de 2: 2^14 conexiones, 2^7 s de idle, 2^10 peticiones, 2^8 ms de tick, 2^5 s de
  espera.
- **Los arreglos que sirven a la 2.0 se hacen en `http`** y llegan a `nightly` portados a mano después de cada
  2.0b / 2.0.N (hasta la 2.1b-10, por un merge). Nunca al revés, salvo la integración de §8.4.11.

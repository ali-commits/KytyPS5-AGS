# AGS session socket

Streamscope captures KytyPS5's SDL/Vulkan window when AGS streams a game. The adapter
requests desktop fullscreen on the nested display. The compositor and SDL determine the
drawable size. The adapter returns `native_frames: false` in `launch.plan`; AGS ignores that
deprecated field. Local launches use the selected fullscreen preference.

The adapter (`kyty-ags-adapter`) speaks AGS extension protocol 2. This session socket is a
separate channel.

## Environment and handshake

MyGS passes `MSS_SESSION_SOCKET` and `MSS_SESSION_PROTOCOL` (`2` from current hosts; `1` is also accepted) on Linux; older hosts pass `AGS_SESSION_SOCKET` and `AGS_SESSION_PROTOCOL`, which the emulator reads when the `MSS_` socket is unset. The FPS file is `MSS_SESSION_FPS_FILE`, or `AGS_SESSION_FPS_FILE` from an older host. The emulator connects
to the same-user Unix `SOCK_SEQPACKET` socket and sends
`{"type":"hello","version":1,"frames":false}` with no file descriptors. AGS replies
`{"type":"accepted","version":1,"frames":false}` before subscribing. AGS may announce its
highest supported version in a `welcome` packet. The emulator selects protocol 1 in its hello
and reconnects if the socket closes.

## Packets

- Unknown packet types from the host are ignored and logged once per type.
- `metrics.subscribe {"keys":[..],"interval_ms":n}` selects metrics by key. An empty list stops
  sampling. The interval is clamped to 1000–3600000 ms. Unknown keys are ignored. A malformed
  subscription leaves the current subscription in place.
- `metrics {"t_ms":..,"values":{..}}` reports only subscribed keys with available values, at the
  requested interval. `t_ms` uses the monotonic clock.
- Kyty's session exposes metrics. The adapter's `values.get` and `values.set` RPCs manage
  settings for later launches. The AGS host supports `settings.apply` on
  protocol 2 session clients.

| Key | Type | Unit | Source |
| --- | --- | --- | --- |
| `game_fps` | number | fps | `FpsStatsLatest().current` |
| `frame_time_ms` | number | ms | `FpsStatsLatest().frame_ms` |
| `guest_memory_mb` | number | MB | `direct_allocated + pooled_allocated + flexible_used`, sampled once a second off the transport thread (`GetGuestMemoryUsedBytes()`); left out until the first sample |
| `shader_compiles` | integer | count | `DebugCounters::ShadersCompiled`, compiles since the current subscription that includes the key (rebased at each new subscribe) |

## Counters and overlay

`Common::DebugCounters` has two independent consumers: the performance overlay (`--perf-overlay`, F2) and metrics. `shader_compiles` turns counter collection on while subscribed and leaves the overlay hidden. F2 and Shift+F2 do nothing while an AGS session socket is in use. Subscribing to `shader_compiles` turns on all counter timers, not only the shader compile one, at the cost the overlay has.

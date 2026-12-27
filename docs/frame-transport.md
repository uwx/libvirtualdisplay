# Frame transport

This is the source path for Nonary/Vibepollo#626. It implements the
owner-authenticated ring, WDF request identity adapter, IddCx producer, and
matching host capture integration. Windows builds of the driver and host include
it; capturing a console display through it stays an explicit host setting.

Remote-session displays (`SunshineRemoteDisplay`, one device per Windows session)
can only be captured this way, because no desktop API reaches another session.
Their swap-chain worker also keeps a copy of the last desktop image and hands it
to a newly registered ring, since a logon screen may present once and stay still.

Protocol 3.8 adds `QueryFrameTransportCapabilities` (read access, no input, a
40-byte `FrameTransportCapabilities` reply) and an owner-authenticated target
query. The schema version is independent of the display-control minor version.
The dispatcher reports zero capabilities without the producer option and reports the
four-slot keyed-mutex ring only when the producer option is enabled.
The host still requires a live target query and successful ring registration
before selecting frame push. The client treats compatible 3.6/3.7 drivers as
having zero capabilities without issuing the new IOCTL. Old control requests
and protocol minimum 3.6 are unchanged.

`FrameRingLifetime` and `FrameRingServer` implement registration and lifetime.
The WDF path obtains the requestor PID from the actual request, binds the live
owner lease/display generation, and takes over six handles the host has already
duplicated into the driver process named by the target reply. The IddCx worker validates its
assigned adapter and active surface mode, copies into a bounded four-texture
ring without waiting on busy slots, publishes keyed-mutex-protected metadata,
and retires resources with the display lifetime. The host adapter consumes a
private D3D11 copy.

## Ownership and retirement implemented here

- Only a live temporary display created with an owner capability can register.
  Lease ID, display ID, owner capability and the driver's display generation
  must all match. Enumeration, permanent displays, plain unowned creation,
  expired leases and pending departure grant no pixel access.
- Registration retains a validated resource bundle only on success. The driver
  owns the six handles as soon as a well-formed request arrives and closes them
  on every failure, including failed authorization. An identical replay of a
  request already seen transfers nothing and closes nothing.
- Each replacement receives a driver-assigned nonzero ring generation. Scoped
  clear, device-loss completion and display departure cannot retire a newer
  ring/display generation. Reset retires registrations without reusing tokens
  during that device lifetime. Unavailable registrations are pruned on new
  registration so display-ID churn cannot retain an unbounded map.
- A producer snapshot retains the bundle across replacement, reset or clear.
  Native code must retain that snapshot through its final GPU access. Removing
  the registration cannot release resources while a snapshot remains alive.
  Rechecking authorization before a new snapshot stops expired/reclaimed or
  departing displays from supplying new work. Work already submitted may finish.
- Retirement also revokes an atomic publication gate shared with every retained
  snapshot. Native producers can check `can_publish()` without calling the store
  or taking the control lock on their frame hot path. The reaper must call
  `retire_unavailable()` even for an idle producer. A native generation-fenced
  publication protocol must handle revocation racing with an already queued copy;
  this primitive alone cannot cancel a GPU operation or publish shared metadata.
- Callers must serialize this object with the referenced `DisplayStore`, whose
  lifetime must exceed its own. It performs no waits or GPU operations. Native
  resource destructors must release owned references without waiting for a host.

## Native constraints and remaining qualification

1. Preserve the control interface ACL (SYSTEM and the broker service). Together
   with the 32-byte owner capability it is the whole authorization for a ring:
   only a caller able to open the device can name handles in WUDFHost's table.
   Broker-mediated requests remain unsupported.
2. The host duplicates handles into the driver, not the reverse: WUDFHost runs as
   LOCAL SERVICE and may not open a SYSTEM process. A request the driver rejects
   as malformed is never adopted, so the host must send only requests that pass
   `valid_frame_ring_request()`. Unnamed handles avoid globally named objects and
   cross-session namespace collisions.
3. Import on the render adapter LUID of the assigned IddCx swap chain. Check
   each actual texture's dimensions, format, array/mip/sample layout, bind flags,
   shared-NT-handle and keyed-mutex support. Restrict v1 to four textures with
   matching SDR BGRA8 or HDR FP16 surfaces. A mode/HDR/adapter change retires the
   old ring; it must never `CopyResource` across incompatible descriptions.
   Preserve protected-content restrictions, HDR/color metadata and the host's
   cursor-composition contract; do not export a hardware-protected source. The
   first host adapter accepts verified SDR P709 only. FP16/scRGB is described
   by the native ring but falls back until end-to-end color mapping is added.
4. The producer tries keyed mutex key 0 with zero timeout; it may reclaim an
   unconsumed key-1 slot only under the shared sequence protocol. Only `S_OK`
   means ownership: `WAIT_TIMEOUT` and `WAIT_ABANDONED` are nonnegative statuses.
   A busy ring drops a frame without waiting. An abandoned mutex, copy/device
   failure or sequence exhaustion retires the exact ring and requests recovery.
5. Publish metadata only after queuing the copy and releasing to key 1 with
   proper GPU submission. The consumer acquires key 1, rechecks generation and
   sequence under ownership, then returns key 0 after its last GPU read completes.
   CPU image destruction alone is insufficient when the encoder/converter is
   still reading. Explicit D3D11/D3D12 fences require a separately negotiated ABI
   and completion protocol; they are not implied by keyed-mutex support.
6. Define a fixed-layout shared header with interprocess atomics, publication
   ordering and sequence-wrap behavior. Stamp driver acquisition QPC, separately
   from scan-out QPC. The event is a hint; the sequence is authoritative. Bound
   retained ring generations when a producer/consumer stalls. Stop, clear,
   unassign, departure, lease reclaim/expiry, consumer crash, device loss and
   driver cleanup must quiesce publication without blocking IddCx callbacks.

## Release and validation gates

Portable tests cover the actual capability client/dispatcher and registration
primitive, including wrong owner, expiry, failed registration, late clear/error,
display recreation and in-flight resource lifetime. They do not execute WDF,
DXGI handle duplication, GPU synchronization or IddCx callbacks.

The current host packages self-signed release v1.6.4 from revision
`2a29ea71a52d15522c95b3de532b6612c54d75cc`, independently of the submodule's
source revision. A driver speaking ring version 1 reports a target size the
version 2 client rejects, so the host falls back to WGC/DDA for console displays.

Validate frame correctness and acquire-to-receiver timing at 60/120/240 Hz on
AMD/NVIDIA/Intel, SDR/HDR, and across pause, resume, mode/adapter changes and
host/driver restart. The linked Rubylight implementation is a useful reference,
but its separate IOCTL namespace and WUDFHost handle-transfer contract are not
compatible with this driver's existing broker interface.

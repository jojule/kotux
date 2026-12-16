# Embedding Kotux

Use the same release for headers, service source and archives. Compile
against the include directory and include `<kotux/Client.h>`. Link
libKotuxClient.a into a client that uses the [mapping and startup
helpers](../include/kotux/Client.h). The host supplies the virtual CPU (vCPU) described
in the [Kotux Machine ABI](machine-interface.md). It also owns the socket,
application lifecycle, permission prompts and platform UI.

## macOS

Create a connected Unix stream socket pair. Launch the native executable
with the service end duplicated onto descriptor 3 and close redundant
handles. [examples/boot.c](../examples/boot.c) shows the exchange. The
service exits on peer EOF, including when a vCPU worker is waiting.

## iOS and iPadOS

1. Add an ExtensionFoundation extension target containing
   [KotuxService.swift](../apple/ios/KotuxService.swift). Use
   [Service.h](../service/Service.h) as its bridging header. Give the
   extension a bundle ID under the host ID.
2. Define an app extension point with no UI in the host. Set
   KOTUX_EXTENSION_POINT to its fully qualified identifier in the
   [extension Info.plist](../apple/Info.plist). Set KOTUX_APP_GROUP to a
   provisioned group in the [entitlements](../apple/Shared.entitlements)
   of both signed targets. Store disks and checkpoints in the shared
   container. Keep the service source and libraries in the extension.
3. Apply the extension build settings and linker flags below. Embed and sign
   the extension before reading its executable UUID for the host manifest.
4. Discover the extension by its bundle ID, launch an AppExtensionProcess,
   create an XPC connection and declare an Objective-C interface with
   `attach(_:reply:)` taking a FileHandle and an Int32 reply. Transfer the
   service end once. A zero reply means the socket is ready. Retain the
   process and connection for the lifetime of the machine.
5. Close the socket after halt or successful suspension. Wait for extension
   termination before requesting a replacement. Drop worker translations
   and all old mappings on disconnect.

Apply these settings to the extension target in both Debug and Release.

```xcconfig
ENABLE_DEBUG_DYLIB = NO
DEAD_CODE_STRIPPING = NO
APPLICATION_EXTENSION_API_ONLY = YES
SKIP_INSTALL = YES
```

[Checkpoint startup](../service/checkpoint.c) looks for the kernel's
writable sections in the extension executable, even on a cold boot.
Keep those sections there when linking. Xcode can otherwise move code
and data into a [separate debug library](https://developer.apple.com/documentation/xcode/understanding-build-product-layout-changes).
If startup returns `ENOEXEC`, check the extension executable with
`otool -l` for sections such as `__kotux_data`, `__kotux_bss` and
`__percpu` in `__DATA`.

Use the following linker flags, replacing DIR with the archive directory.

```
-Wl,-force_load,DIR/kernel.a
-Wl,-force_load,DIR/libKotuxService.a
-Wl,-sectalign,__DATA,__percpu_first,1000
-Wl,-sectalign,__DATA,__tracepoints,20
-Wl,-u,_kotux_ram_map
```

The verification build uses `_kotux_ram_verify` as its guard instead.

## Native visionOS

Apple Vision Pro support is experimental. The native adapter runs in the
host process. The iPhone and iPad extension model failed installation
in our native visionOS tests.

A physical Apple Vision Pro running visionOS 27.3 (24N311) rejected the
app-defined extension point at install time. Both a plist declaration and
a compiler-generated binding returned `AppexBundleUnknownExtensionPointIdentifier`.
The installer required an Apple extension point. The visionOS 27.2 and 27.3
simulators also rejected the app-defined extension point.

The native visionOS host links the kernel as an embedded dynamic
framework. Add [Lifecycle.c](../apple/visionos/Lifecycle.c) to it
and add `include/kotux` to the header search path. Set
`DEAD_CODE_STRIPPING = NO`, use the service linker flags above and
export only `_machine_serve`. Call `machine_serve(fd)`
on a serial background queue with a fresh socket pair. Use the framework
UUID when matching saved state.

Quiesce and wait for a durable suspend or halt before disconnecting. The
worker joins guest threads and restores kernel globals before the next
connection. Do not run two instances in the same process. A crash or fatal
protocol violation can terminate the host. Evaluate the implications of
linking the framework before distributing an embedding application.

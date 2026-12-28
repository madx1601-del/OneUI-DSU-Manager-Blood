# OneUI DSU Manager (Pure Blood + Vulkan)

A zero-Java, zero-Kotlin, zero-DEX Android `NativeActivity` (`android:hasCode="false"`) DSU Manager written in [anomalyco/blood](https://github.com/anomalyco/blood) (`v0.0.25`) targeting `android-arm64` with Vulkan 1.1 rendering.

## Files
- `package.blood` — Blood package manifest linking `pkg/ui/android` C23 Vulkan host + `dsu_sys.c`
- `main.blood` — UI, state management, modals, file browser, and `blood_android_*` exports
- `dsu.blood` — Root DSU engine over `su` + `gsi_tool`
- `dsu_sys.c` — C23 `popen`, detached `setsid` background spawn, `statvfs`, and small-file read shim
- `AndroidManifest.xml` — Zero-Java `NativeActivity` manifest (`com.oneui.dsumanager.blood`)

## Size
- Signed APK: **647,588 bytes (~632 KB)** vs ~18.9 MB for the Kotlin + Jetpack Compose + Oneuix build.

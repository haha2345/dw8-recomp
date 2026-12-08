#!/usr/bin/env python3
"""
tools/android/apply_dxvk_android_patch.py

Idempotently applies minimal, strictly `#if defined(__ANDROID__)`-guarded
Android runtime compatibility hooks to third_party/dxvk so libdxvk_d3d9.so:
  1. Uses libadrenotools/Turnip's vkGetInstanceProcAddr exported by libdw8recomp.so
     (`dw8_android_get_vk_instance_proc_addr`) before falling back to libvulkan.so.
  2. Loads `libSDL2.so` (Android SONAME) instead of `libSDL2-2.0.so.0`.
  3. Returns Android Vulkan WSI instance extensions directly without calling
     SDL_Vulkan_LoadLibrary(nullptr) (which would load system libvulkan.so).
  4. Creates VkSurfaceKHR directly on the active Turnip VkInstance using
     MainActivity's ANativeWindow (`dw8_android_get_native_window`).

Zero effect on non-Android (Linux x86_64 / Windows) builds.
"""

from pathlib import Path
import sys


def patch_file(path: Path, marker: str, replacements: list[tuple[str, str]]) -> None:
    raw = path.read_bytes()
    eol = "\r\n" if b"\r\n" in raw else "\n"
    text = raw.decode("utf-8").replace("\r\n", "\n")

    if marker in text:
        print(f"[INFO] Already patched: {path.name}")
        return

    for old, new in replacements:
        if old not in text:
            raise RuntimeError(f"Expected snippet not found in {path}:\n{old}")
        text = text.replace(old, new, 1)

    path.write_bytes(text.replace("\n", eol).encode("utf-8"))
    print(f"[OK] Patched: {path.name}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <path-to-third_party/dxvk>", file=sys.stderr)
        return 2

    dxvk_root = Path(sys.argv[1])

    # 1. src/vulkan/vulkan_loader.cpp: prefer libadrenotools/Turnip vkGetInstanceProcAddr
    patch_file(
        dxvk_root / "src/vulkan/vulkan_loader.cpp",
        "dw8_android_get_vk_instance_proc_addr",
        [
            (
                "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n"
                "    static const std::array dllNames = {",
                "  static std::pair<HMODULE, PFN_vkGetInstanceProcAddr> loadVulkanLibrary() {\n"
                "#if defined(__ANDROID__)\n"
                "    // Prefer pre-loaded Mesa Turnip handle from libadrenotools (exported by libdw8recomp.so).\n"
                "    using PfnDw8GetVkProc = PFN_vkGetInstanceProcAddr(*)();\n"
                "    if (auto getProcFn = reinterpret_cast<PfnDw8GetVkProc>(\n"
                "            dlsym(RTLD_DEFAULT, \"dw8_android_get_vk_instance_proc_addr\"))) {\n"
                "      if (auto proc = getProcFn()) {\n"
                "        Logger::info(str::format(\n"
                "            \"Vulkan: Using libadrenotools/Turnip vkGetInstanceProcAddr @ 0x\",\n"
                "            std::hex, reinterpret_cast<uintptr_t>(proc)));\n"
                "        return std::make_pair(nullptr, proc);\n"
                "      }\n"
                "    }\n"
                "#endif\n"
                "\n"
                "    static const std::array dllNames = {",
            )
        ],
    )

    # 2. src/wsi/sdl2/wsi_platform_sdl2.cpp: Android libSDL2.so SONAME + WSI extensions
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_platform_sdl2.cpp",
        "VK_KHR_android_surface",
        [
            (
                "#elif defined(__APPLE__)\n"
                "        \"libSDL2-2.0.0.dylib\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"",
                "#elif defined(__APPLE__)\n"
                "        \"libSDL2-2.0.0.dylib\"\n"
                "#elif defined(__ANDROID__)\n"
                "        \"libSDL2.so\"\n"
                "#else\n"
                "        \"libSDL2-2.0.so.0\"",
            ),
            (
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);",
                "  std::vector<const char *> Sdl2WsiDriver::getInstanceExtensions() {\n"
                "#if defined(__ANDROID__)\n"
                "    // Avoid SDL_Vulkan_LoadLibrary(nullptr) opening system libvulkan.so instead of Turnip.\n"
                "    return { \"VK_KHR_surface\", \"VK_KHR_android_surface\" };\n"
                "#else\n"
                "    SDL_Vulkan_LoadLibrary(nullptr);",
            ),
            (
                "    return extensionNames;\n"
                "  }",
                "    return extensionNames;\n"
                "#endif\n"
                "  }",
            ),
        ],
    )

    # 3. src/wsi/sdl2/wsi_window_sdl2.cpp: create VkSurfaceKHR via Turnip + ANativeWindow
    patch_file(
        dxvk_root / "src/wsi/sdl2/wsi_window_sdl2.cpp",
        "dw8_android_get_native_window",
        [
            (
                "#include <windows.h>\n"
                "#include <SDL_vulkan.h>",
                "#include <windows.h>\n"
                "#include <SDL_vulkan.h>\n"
                "\n"
                "#if defined(__ANDROID__)\n"
                "#include <android/native_window.h>\n"
                "#include <dlfcn.h>\n"
                "#include <vulkan/vulkan_android.h>\n"
                "#endif",
            ),
            (
                "  VkResult Sdl2WsiDriver::createSurface(\n"
                "          HWND                      hWindow,\n"
                "          PFN_vkGetInstanceProcAddr pfnVkGetInstanceProcAddr,\n"
                "          VkInstance                instance,\n"
                "          VkSurfaceKHR*             pSurface) {\n"
                "    SDL_Window* window = fromHwnd(hWindow);",
                "  VkResult Sdl2WsiDriver::createSurface(\n"
                "          HWND                      hWindow,\n"
                "          PFN_vkGetInstanceProcAddr pfnVkGetInstanceProcAddr,\n"
                "          VkInstance                instance,\n"
                "          VkSurfaceKHR*             pSurface) {\n"
                "#if defined(__ANDROID__)\n"
                "    using PfnDw8GetNativeWindow = ANativeWindow*(*)();\n"
                "    if (auto getWinFn = reinterpret_cast<PfnDw8GetNativeWindow>(\n"
                "            dlsym(RTLD_DEFAULT, \"dw8_android_get_native_window\"))) {\n"
                "      if (ANativeWindow* nativeWin = getWinFn()) {\n"
                "        auto createAndroidSurface = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(\n"
                "            pfnVkGetInstanceProcAddr(instance, \"vkCreateAndroidSurfaceKHR\"));\n"
                "        if (createAndroidSurface) {\n"
                "          VkAndroidSurfaceCreateInfoKHR createInfo = { };\n"
                "          createInfo.sType  = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;\n"
                "          createInfo.window = nativeWin;\n"
                "          return createAndroidSurface(instance, &createInfo, nullptr, pSurface);\n"
                "        }\n"
                "      }\n"
                "    }\n"
                "#endif\n"
                "    SDL_Window* window = fromHwnd(hWindow);",
            ),
        ],
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

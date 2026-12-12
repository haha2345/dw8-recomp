# Registry Configuration, Save-Data Paths & Dynamic Loading Specification

Target binary: `Launch.exe` (DW8XLCE TC/SC PC release, internal window/mutex tag `SM7EX_WIN_TC`), cross-checked read-only against `Config.exe` (`G:\tamba\Projects\SM7_EX\Target_WIN\ToolProject\Config_TW\Release\Config.pdb`).  
Reproducible extraction script: [GhidraExportVcompConfig.java](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/GhidraExportVcompConfig.java).

---

## 1. Registry Architecture & Key Paths

`Launch.exe` imports only 4 `ADVAPI32.dll` functions, all wrapped by just **two** low-level helpers and **one** key-path builder:

| Function VA | Role | Underlying Win32 APIs | Calling Convention / Custom Regs |
| :---: | :--- | :--- | :--- |
| `0x009c3190` | Build registry subkey path | `_sprintf_s(buf, 0x104, "Software\\%s\\%s\\%s", company, title, section)` | `__cdecl` (`buf`, `section`) |
| `0x009c3df0` | Read `REG_DWORD` value | `RegOpenKeyExA(HKEY_CURRENT_USER, path, 0, KEY_ALL_ACCESS, &hKey)` + `RegQueryValueExA(hKey, valName, NULL, NULL, outPtr, &cb=4)` | Custom: stack `[esp+4]` = `section`, **`ESI`** = `valName`, **`EDI`** = `DWORD *out`, returns `bool` in **`AL`** (`1` = success) |
| `0x009c3e90` | Write `REG_DWORD` value | `RegCreateKeyExA(HKEY_CURRENT_USER, path, 0, "", 0, KEY_ALL_ACCESS, NULL, &hKey, &disp)` + `RegSetValueExA(hKey, valName, 0, REG_DWORD, &val, 4)` | Custom: stack `[esp+4]` = `section`, stack `[esp+8]` = `DWORD val`, **`ESI`** = `valName`, returns `bool` in **`AL`** |

> **Important shim notes for `runtime/win32`**:
> 1. `0x009c3df0` and `0x009c3e90` **never call `RegCloseKey`** (it is not even imported!). The Win32 registry shim should either return lightweight non-leaking pseudo-handles (e.g., static section IDs) or recycle handles safely.
> 2. `0x009c3e90` checks `disp == REG_CREATED_NEW_KEY (1) || disp == REG_OPENED_EXISTING_KEY (2)` after `RegCreateKeyExA`; the shim **must** write `1` or `2` to `*lpdwDisposition` when `lpdwDisposition != NULL`, otherwise `RegSetValueExA` is skipped and the write fails!
> 3. Every value read or written by `Launch.exe` is strictly a 4-byte **`REG_DWORD`** (`dwType == 4`, `cbData == 4`). No `REG_SZ` or `REG_BINARY` values are used by `Launch.exe`.

### Exact `HKEY_CURRENT_USER` Key Paths

`0x009c3190` looks up string IDs `0x46` (company) and `0x66` (title) from the embedded `"XL"` string tables (`0x00a55224`, initialized by `0x007f94e0`, indexed by `DAT_00ac208c` where `0` = Traditional Chinese CP950 at `0x00a52928` and `1` = Simplified Chinese GBK at `0x00a53d68`). Both tables contain the **exact same ASCII strings**:

- ID `0x46` (`company`): **`TecmoKoei`**
- ID `0x66` (`title`): **`Shin Sangokumusou 7 TC`**

Therefore, all registry access in `Launch.exe` targets exactly **two** `HKEY_CURRENT_USER` (`0x80000001`) subkeys:

1. `HKEY_CURRENT_USER\Software\TecmoKoei\Shin Sangokumusou 7 TC\Graphic Setting`
2. `HKEY_CURRENT_USER\Software\TecmoKoei\Shin Sangokumusou 7 TC\Sound Setting`

*(Cross-check note: `Config.exe` contains a second unused resource block referencing `Shin Sangokumusou 7` and also mentions `Install`, `InstallInfo`, and `Gamma`. Binary inspection confirms `Launch.exe` has **0** references to `InstallInfo` and never reads or writes `Gamma` via the registry.)*

---

## 2. Complete Registry Value Schema (17 Values)

All in-memory settings live in a singleton struct at `0x00abba80`–`0x00abbabf` (constructed with defaults by `0x009b7620`, loaded by `0x009c8180(bool loadDisplayModes)`, and saved back by `0x009c8630` + individual setters `0x009c7310`–`0x009c750a`).

### 2.1 `Graphic Setting` Subkey (14 `REG_DWORD` Values)

| Value Name | Type | Global Addr | Valid Range | Default (`0x009b7620` / Missing) | Out-of-Range Fallback | Semantics & Notes |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| `Resolution` | `REG_DWORD` | `0x00abba90` | `0..10` | `3` (`1280x720`) | `3` | Index into 11-entry table at `0x00a03b20`/`0x00a03b38` (see §2.3). Only read when `0x009c8180(1)` is called at boot (`0x009c9000`). If `DAT_00abba4c == 1`, `0x009bd800` pre-sets `5` (`1280x960`). |
| `WindowMode` | `REG_DWORD` | `0x00abba94` | `0..1` | `0` | `0` | `0` = Fullscreen, `1` = Windowed. Read via `0x009c7640` (auto-creates registry value `0` if missing). Only read when `loadDisplayModes != 0`. |
| `Vsync` | `REG_DWORD` | `0x00abbab8` | `0..2` | `1` | `1` | Frame rate / VSync mode (`0x009ca3b0`, `0x0078c600`): `0` = Off, `1` = 60 FPS (`60 / 1`, `DAT_00ab9a90 = 1`), `2` = 30 FPS (`60 / 2`, `DAT_00ab9a90 = 2`). Read via `0x009c75e0` (auto-writes `1` if missing). |
| `Filter` | `REG_DWORD` | `0x00abba98` | `0..3` | `1` | `1` | Texture filtering across sampler stages `0..15` (`0x009beb7d`, `0x009c9f15`): `0` = **Anisotropic** (`D3DTEXF_ANISOTROPIC`, `MaxAnisotropy` >= 4), `1` = **Trilinear** (`LINEAR` + `LINEAR` mip), `2` = **Bilinear** (`LINEAR` + `NONE` mip), `3` = **Point / Off**. |
| `Setting` | `REG_DWORD` | `0x00abba9c` | `0..3` (write `<= 4`) | `1` (Medium) | `1` | Master graphics quality preset (see §2.4, `0x009bd860` / `0x009ca760`): **`0` = High (高)**, **`1` = Medium (中)**, **`2` = Low (低)**, `3` = Custom (自訂). **When `Setting` is `0`, `1`, or `2`, `0x009c8180` calls `0x009bd860(preset)` and SKIPS reading `Character`, `Fog`, `LOD`, `Texture`, `Shadow`, `Shader`!** Individual detail keys are only read when `Setting == 3` (Custom). |
| `Character` | `REG_DWORD` | `0x00abbaa0` | `0..2` (write `<= 3`) | `1` | `1` | Crowd / on-screen character density (`0x008fe799`, `0x00408e65`): **`0` = Most (`150` visible troops, `0.67`)**, **`1` = Many (`100`, `0.33`)**, **`2` = Normal (`50`, `0.33`)**. Only read if `Setting == 3`. |
| `Fog` | `REG_DWORD` | `0x00abbaa4` | `0..2` (write `<= 3`) | `1` | `1` | View / fog draw distance (`0x006074a3`): **`0` = Farthest (`1.00x`)**, **`1` = Far (`0.50x`)**, **`2` = Normal (`0.25x`)**. Only read if `Setting == 3`. |
| `LOD` | `REG_DWORD` | `0x00abbaa8` | `0..2` (write `<= 3`) | `1` | `1` | Character & stage geometry LOD (`0x0088972f`): **`0` = High (full high-poly character/soldier meshes)**, **`1` = Medium**, **`2` = Low (low-poly dummy meshes)**. Only read if `Setting == 3`. |
| `Texture` | `REG_DWORD` | `0x00abbaac` | `0..2` (write `<= 3`) | `1` | `1` | Texture mip-level skip bias (`0x005cafb1`, `0x009bec64`): **`0` = High (`+0` mip skip, full-res)**, **`1` = Medium (`+1` mip skip)**, **`2` = Low (`+2` mip skip)**. Only read if `Setting == 3`. |
| `Shadow` | `REG_DWORD` | `0x00abbab0` | `0..1` (write `<= 2`) | `0` | `0` | Dynamic shadow quality (`0x00632caf`, `0x009bce02`): **`0` = On / High (dynamic shadows enabled)**, **`1` = Off / Low**. Only read if `Setting == 3`. |
| `Shader` | `REG_DWORD` | `0x00abbab4` | `0..2` (write `<= 3`) | `1` | `1` | Shader / lighting complexity (`0x0088977c`, `0x009bce33`): **`0` = High**, **`1` = Medium**, **`2` = Low**. Only read if `Setting == 3`. |
| `PostEffect` | `REG_DWORD` | `0x00abbabc` | `0..2` | `1` | `1` | Post-processing effects (`0x0040307d`, `0x0063adf1`, `0x0063b833`, `0x009c0417`): **`0` = High (Light Shafts + Depth-of-Field blur + Bloom)**, **`1` = Standard Sharp (Bloom/ToneMap without DoF blur)**, **`2` = Off**. Preset High sets `0`, Med sets `1`, Low sets `2`. |
| `MovieMode` | `REG_DWORD` | `0x00abba80` | `0..2` | `0` | `0` | Cutscene / WMV video playback quality/mode (`0..2`). Read via `0x009c77b0` (auto-writes `0` if missing). |
| `Language` | `REG_DWORD` | *(returned to `0x0078c600`)* | `0..1` | `(GetUserDefaultLangID() & 0x3FF) == 0x04 ? 1 : 0` | `0` | Read by `0x009c7510` during boot (`0x0078c600`). Auto-writes default (`1` if `PRIMARYLANGID == LANG_CHINESE`, else `0`) if missing. |

### 2.2 `Sound Setting` Subkey (3 `REG_DWORD` Values)

| Value Name | Type | Global Addr | Valid Range | Default | Out-of-Range Fallback | Helper VA | Semantics |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| `BgmVolume` | `REG_DWORD` | `0x00abba84` | `0..15` (`0x0..0xf`) | `15` (`0xf`) | `15` | `0x009c7750` | Music volume (16 discrete steps; auto-writes `15` if missing). |
| `SeVolume` | `REG_DWORD` | `0x00abba88` | `0..15` (`0x0..0xf`) | `15` (`0xf`) | `15` | `0x009c76f0` | Sound effects volume (16 discrete steps; auto-writes `15` if missing). |
| `VoiceVolume` | `REG_DWORD` | `0x00abba8c` | `0..15` (`0x0..0xf`) | `15` (`0xf`) | `15` | `0x009c7690` | Voice volume (16 discrete steps; auto-writes `15` if missing). |

### 2.3 Resolution Index Table (`0x00a03b20` widths / `0x00a03b38` heights)

Validated against D3D9 `EnumAdapterModes(0, D3DFMT_X8R8G8B8, ...)` in `0x009baa10` (`0x00abb9d0` availability flags):

| Index | Width | Height | Aspect | Notes |
| :-: | :-: | :-: | :---: | :--- |
| `0` | 640 | 480 | 4:3 | |
| `1` | 800 | 600 | 4:3 | |
| `2` | 1024 | 768 | 4:3 | |
| **`3`** | **1280** | **720** | **16:9** | **Default** |
| `4` | 1280 | 768 | 5:3 | |
| `5` | 1280 | 960 | 4:3 | Fallback set by `0x009bd800` when `DAT_00abba4c == 1` |
| `6` | 1280 | 1024 | 5:4 | |
| `7` | 1600 | 900 | 16:9 | |
| `8` | 1600 | 1200 | 4:3 | |
| `9` | 1920 | 1080 | 16:9 | Native 1080p (recommended for Retroid Pocket 6) |
| `10` | 1920 | 1200 | 16:10 | |

### 2.4 Master Quality Preset Table (`0x009bd860` & `0x009ca760`)

| `Setting` | Preset Name | `Character` | `Fog` | `LOD` | `Texture` | `Shadow` | `Shader` | `PostEffect` |
| :-: | :--- | :-: | :-: | :-: | :-: | :-: | :-: | :-: |
| `0` | **High (高)** | `0` (Most/150) | `0` (Farthest) | `0` (High) | `0` (High/+0 mip) | `0` (On) | `0` (High) | `0` (High/DoF) |
| `1` | Medium (中 / Default) | `1` (Many/100) | `1` (Far) | `1` (Medium) | `1` (Medium/+1) | `0` (On) | `1` (Medium) | `1` (Sharp Bloom) |
| `2` | **Low (低)** | `2` (Normal/50) | `2` (Normal) | `2` (Low) | `2` (Low/+2) | `1` (Off) | `2` (Low) | `2` (Off) |
| `3` | Custom (自訂) | *(read from registry)* | *(read)* | *(read)* | *(read)* | *(read)* | *(read)* | *(read)* |

---

## 3. Save-Data & Input-Binding File Paths (`SHELL32.dll`)

All `SHGetSpecialFolderPathA` calls (`0x009c2fe0`, `0x009c3380`, `0x009c3670`) pass `csidl = 5` (`CSIDL_PERSONAL`, i.e., the user's `Documents` folder) and append `ID 0x46` (`TecmoKoei`) and `ID 0x66` (`Shin Sangokumusou 7 TC`).

**Controller & keyboard bindings are NOT stored in the registry** — they are persisted as binary `.dat` files in the user profile root alongside the `Savedata\` folder!

| Function VA | APIs Used | Constructed Path (`<DOCS>` = `SHGetSpecialFolderPathA(CSIDL_PERSONAL)`) | Purpose & Format |
| :---: | :--- | :--- | :--- |
| `0x009c2fe0` | `SHGetSpecialFolderPathA(hwnd, buf, 5, TRUE)` | `<DOCS>\TecmoKoei\Shin Sangokumusou 7 TC\Savedata\` | Save directory path builder (called by `0x009c3d60` dir-exists check via `_chdir`, `0x009c72a0` `SHCreateDirectoryExA`, `0x009c7250` save reader, `0x009c80a0` save writer). |
| `0x009c7250` / `0x009c80a0` | `0x009c2fe0`, `SHCreateDirectoryExA`, `GetFileAttributesA`, `SetFileAttributesA`, `CreateFileA` | `<DOCS>\TecmoKoei\Shin Sangokumusou 7 TC\Savedata\save.dat` | Main game save file. Read/written by `0x009c9160` / `0x009c9280`: 4-byte checksum/header (`0x009bd760`/`0x009bd680`) + payload (`0xa28a7` bytes when mode==1, else `*(size_t*)(mgr+0x1c)`). Clears `FILE_ATTRIBUTE_READONLY` (`0x1`) before overwriting. |
| `0x009c3670(slot)` | `SHGetSpecialFolderPathA(NULL, buf, 5, FALSE)`, `SHCreateDirectoryExA`, `fopen("rb")` | `slot=0`: `<DOCS>\TecmoKoei\Shin Sangokumusou 7 TC\inputmap1.dat`<br>`slot=1`: `<DOCS>\TecmoKoei\Shin Sangokumusou 7 TC\inputmap2.dat`<br>`slot=2`: `<DOCS>\TecmoKoei\Shin Sangokumusou 7 TC\inputmapm.dat` | Loads input mappings (`0x009c3f40` at boot, `0x009c9330`/`0x009c9450` on save load). Fixed binary size check: `0x14 + N * 0x2c` bytes (`N = 0x18` = 24 entries / 1076 bytes for P1 & P2; `N = 0x15` = 21 entries / 944 bytes for slot 2). Header: 5 x `uint32` (`flag`, `param`, `count`, 2 x global `0x00a60290`); Body: `N` x (`uint32 index` + `0x28`-byte binding record into `0x00aaf2c8 + slot * 0x3cc`). Falls back to defaults (`0x009bc860`) if missing or wrong size. |
| `0x009c3380(slot)` | `SHGetSpecialFolderPathA(NULL, buf, 5, FALSE)`, `fopen("wb")` | Same `inputmap{1,2,m}.dat` paths | Writes input mappings (`0x009c9400` / `0x009c9520` on save). |

### Android / Linux Port Mapping Recommendation
- Map `SHGetSpecialFolderPathA(..., CSIDL_PERSONAL=5, ...)` to the app's persistent writable storage directory (e.g., `<Android internal filesDir>/dw8_docs` or `~/.local/share/dw8-recomp/docs`).
- Normalize `\` to `/` in `fopen`, `CreateFileA`, `_chdir`, `GetFileAttributesA`, `SetFileAttributesA`, and `SHCreateDirectoryExA` (creating parent directories recursively, returning `ERROR_SUCCESS (0)` if created or already exists).
- Back the registry shim (`RegOpenKeyExA`/`RegCreateKeyExA`/`RegQueryValueExA`/`RegSetValueExA`) with a simple JSON/INI file in the same config directory (e.g., `dw8_config.ini`), pre-populated with sensible defaults (`Resolution=9` [1920x1080] or `3` [1280x720], `WindowMode=1`, `Vsync=1`, `BgmVolume=15`, `SeVolume=15`, `VoiceVolume=15`).

---

## 4. Dynamic Loading Audit (`LoadLibraryA` / `LoadLibraryW` / `GetProcAddress`)

Every dynamic library and symbol lookup in `Launch.exe` has been audited. **There is zero dynamic plugin loading, zero hidden graphics/audio/input DLL loading, and zero anti-cheat/DRM dynamic loading.**

### 4.1 Game / Middleware Callers (`LoadLibraryA` & `GetProcAddress`)

| Function VA | API Called | Target DLL / Symbol(s) | Callers & Identification |
| :---: | :--- | :--- | :--- |
| `0x005abb80` | `LoadLibraryA` (`0x009d3158`) | `"OleAut32.dll"` (cached in `0x00a84200`) | Only called by `0x005ae710` and `0x005ae7f0`. |
| `0x005ae710` | `GetProcAddress` (`0x009d3164`) | `"LoadRegTypeLib"`, `"LoadTypeLib"` (fallback `L"control.tlb"`) | DirectShow BaseClasses (`strmbase.lib`) **`CBaseDispatch::GetTypeInfo`**, called only by COM vtable thunk `0x005ae8e0`. Looks up `LIBID_QuartzTypeLib` (`56a868b0-0ad4-11ce-b03a-0020af0ba770` at `0x009d3510`) and `IID_IMediaPosition` (`56a868b2-0ad4-11ce-b03a-0020af0ba770` at `0x009d3520`). |
| `0x005ae7f0` | `GetProcAddress` (`0x009d3164`) | `"LoadRegTypeLib"`, `"LoadTypeLib"` (fallback `L"control.tlb"`) | DirectShow BaseClasses **`CBaseDispatch::GetIDsOfNames`**, called only by COM vtable thunk `0x005ae910`. Same GUIDs (`0x009d3510`, `0x009d3520`). |

**Port impact**: `0x005abb80`, `0x005ae710`, and `0x005ae7f0` are unreachable dead COM `IDispatch` automation boilerplate pulled in by the statically linked DirectShow BaseClasses (`CVideoTextureRenderer`). Returning `NULL` from `LoadLibraryA("OleAut32.dll")` is completely safe.

### 4.2 MSVC 2010 CRT Callers (`LoadLibraryW` & `GetProcAddress`)

| Function VA | CRT Symbol | Target DLL / Symbols | Port Shim Guidance |
| :---: | :--- | :--- | :--- |
| `0x005b921e` | `__mtinit` | `GetModuleHandleW(L"KERNEL32.DLL")` → `GetProcAddress("FlsAlloc", "FlsGetValue", "FlsSetValue", "FlsFree")` | **Auto-fallback built into CRT**: if `GetProcAddress` returns `NULL` for any `Fls*` symbol, `__mtinit` seamlessly falls back to imported `TlsAlloc`/`TlsGetValue`/`TlsSetValue`/`TlsFree`! |
| `0x005b1764` | `___crtCorExitProcess` | `GetModuleHandleW(L"mscoree.dll")` → `GetProcAddress("CorExitProcess")` | .NET CLR exit hook. Return `NULL` from `GetModuleHandleW(L"mscoree.dll")` so CRT skips it cleanly. |
| `0x005c3af7` | `___crtMessageBoxW` | `LoadLibraryW(L"USER32.DLL")` → `MessageBoxW`, `GetActiveWindow`, `GetLastActivePopup`, `GetUserObjectInformationW`, `GetProcessWindowStation` | Only invoked on fatal CRT runtime error (`__NMSG_WRITE`). Safe to return `NULL` (or log the error text if intercepted). |

from __future__ import annotations

import ctypes
import ctypes.util
import functools
import os
import platform
import sys
import uuid

AUTO_BACKEND = "auto"

RENDER_BACKENDS = {
    "win32": ("d3d12", "d3d11", "opengl", "vulkan"),
    "darwin": ("metal", "opengl"),
    "linux": ("opengl", "vulkan"),
}

RENDER_BACKEND_LABELS = {
    "auto": "Auto",
    "vulkan": "Vulkan",
    "d3d11": "D3D11",
    "d3d12": "D3D12",
    "metal": "Metal",
    "opengl": "OpenGL",
}


class _GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", ctypes.c_uint32),
        ("Data2", ctypes.c_uint16),
        ("Data3", ctypes.c_uint16),
        ("Data4", ctypes.c_ubyte * 8),
    ]


class _PixelFormatDescriptor(ctypes.Structure):
    _fields_ = [
        ("nSize", ctypes.c_uint16),
        ("nVersion", ctypes.c_uint16),
        ("dwFlags", ctypes.c_uint32),
        ("iPixelType", ctypes.c_ubyte),
        ("cColorBits", ctypes.c_ubyte),
        ("cRedBits", ctypes.c_ubyte),
        ("cRedShift", ctypes.c_ubyte),
        ("cGreenBits", ctypes.c_ubyte),
        ("cGreenShift", ctypes.c_ubyte),
        ("cBlueBits", ctypes.c_ubyte),
        ("cBlueShift", ctypes.c_ubyte),
        ("cAlphaBits", ctypes.c_ubyte),
        ("cAlphaShift", ctypes.c_ubyte),
        ("cAccumBits", ctypes.c_ubyte),
        ("cAccumRedBits", ctypes.c_ubyte),
        ("cAccumGreenBits", ctypes.c_ubyte),
        ("cAccumBlueBits", ctypes.c_ubyte),
        ("cAccumAlphaBits", ctypes.c_ubyte),
        ("cDepthBits", ctypes.c_ubyte),
        ("cStencilBits", ctypes.c_ubyte),
        ("cAuxBuffers", ctypes.c_ubyte),
        ("iLayerType", ctypes.c_ubyte),
        ("bReserved", ctypes.c_ubyte),
        ("dwLayerMask", ctypes.c_uint32),
        ("dwVisibleMask", ctypes.c_uint32),
        ("dwDamageMask", ctypes.c_uint32),
    ]


class _VkApplicationInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("pApplicationName", ctypes.c_char_p),
        ("applicationVersion", ctypes.c_uint32),
        ("pEngineName", ctypes.c_char_p),
        ("engineVersion", ctypes.c_uint32),
        ("apiVersion", ctypes.c_uint32),
    ]


class _VkInstanceCreateInfo(ctypes.Structure):
    _fields_ = [
        ("sType", ctypes.c_uint32),
        ("pNext", ctypes.c_void_p),
        ("flags", ctypes.c_int32),
        ("pApplicationInfo", ctypes.POINTER(_VkApplicationInfo)),
        ("enabledLayerCount", ctypes.c_uint32),
        ("ppEnabledLayerNames", ctypes.c_void_p),
        ("enabledExtensionCount", ctypes.c_uint32),
        ("ppEnabledExtensionNames", ctypes.c_void_p),
    ]


def _toGuid(value: str) -> _GUID:
    parsed = uuid.UUID(value)
    return _GUID(
        parsed.time_low,
        parsed.time_mid,
        parsed.time_hi_version,
        (ctypes.c_ubyte * 8)(*parsed.bytes[8:]),
    )


_IID_ID3D12DEVICE = _toGuid("189819f1-1db6-4b57-be54-1821339b85f7")


def _releaseCom(pointer) -> None:
    if not pointer:
        return
    vtable = ctypes.cast(pointer, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    release = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vtable[2])
    release(pointer)


def _hasD3D12() -> bool:
    try:
        library = ctypes.WinDLL("d3d12")
    except OSError:
        return False
    create = library.D3D12CreateDevice
    create.argtypes = [
        ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(_GUID), ctypes.POINTER(ctypes.c_void_p),
    ]
    create.restype = ctypes.c_long
    device = ctypes.c_void_p()
    result = create(None, 0xB000, ctypes.byref(_IID_ID3D12DEVICE), ctypes.byref(device))
    if result != 0:
        return False
    _releaseCom(device)
    return True


def _hasD3D11() -> bool:
    try:
        library = ctypes.WinDLL("d3d11")
    except OSError:
        return False
    create = library.D3D11CreateDevice
    create.argtypes = [
        ctypes.c_void_p, ctypes.c_uint, ctypes.c_void_p, ctypes.c_uint, ctypes.c_void_p,
        ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(ctypes.c_uint), ctypes.c_void_p,
    ]
    create.restype = ctypes.c_long
    device = ctypes.c_void_p()
    result = create(None, 1, None, 0, None, 0, 7, ctypes.byref(device), None, None)
    if result != 0:
        return False
    _releaseCom(device)
    return True


def _hasOpenGLWindows() -> bool:
    try:
        user32 = ctypes.WinDLL("user32")
        gdi32 = ctypes.WinDLL("gdi32")
        opengl32 = ctypes.WinDLL("opengl32")
    except OSError:
        return False
    user32.CreateWindowExW.argtypes = [
        ctypes.c_uint, ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
    ]
    user32.CreateWindowExW.restype = ctypes.c_void_p
    user32.GetDC.argtypes = [ctypes.c_void_p]
    user32.GetDC.restype = ctypes.c_void_p
    user32.ReleaseDC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    user32.DestroyWindow.argtypes = [ctypes.c_void_p]
    gdi32.ChoosePixelFormat.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(_PixelFormatDescriptor),
    ]
    gdi32.ChoosePixelFormat.restype = ctypes.c_int
    gdi32.SetPixelFormat.argtypes = [
        ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(_PixelFormatDescriptor),
    ]
    gdi32.SetPixelFormat.restype = ctypes.c_int
    opengl32.wglCreateContext.argtypes = [ctypes.c_void_p]
    opengl32.wglCreateContext.restype = ctypes.c_void_p
    opengl32.wglMakeCurrent.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    opengl32.wglMakeCurrent.restype = ctypes.c_int
    opengl32.wglDeleteContext.argtypes = [ctypes.c_void_p]
    window = user32.CreateWindowExW(0, "STATIC", "", 0, 0, 0, 1, 1, None, None, None, None)
    if not window:
        return False
    dc = user32.GetDC(window)
    supported = False
    if dc:
        descriptor = _PixelFormatDescriptor()
        descriptor.nSize = ctypes.sizeof(_PixelFormatDescriptor)
        descriptor.nVersion = 1
        descriptor.dwFlags = 0x4 | 0x20 | 0x1
        descriptor.cColorBits = 32
        descriptor.cDepthBits = 24
        pixelFormat = gdi32.ChoosePixelFormat(dc, ctypes.byref(descriptor))
        if pixelFormat and gdi32.SetPixelFormat(dc, pixelFormat, ctypes.byref(descriptor)):
            context = opengl32.wglCreateContext(dc)
            if context:
                supported = bool(opengl32.wglMakeCurrent(dc, context))
                opengl32.wglMakeCurrent(None, None)
                opengl32.wglDeleteContext(context)
        user32.ReleaseDC(window, dc)
    user32.DestroyWindow(window)
    return supported


def _hasOpenGLUnix() -> bool:
    if sys.platform == "darwin":
        return True
    for name in ("libGL.so.1", "libEGL.so.1"):
        try:
            ctypes.CDLL(name)
            return True
        except OSError:
            continue
    return False


def _hasVulkan() -> bool:
    try:
        if sys.platform == "win32":
            library = ctypes.WinDLL("vulkan-1")
        else:
            library = ctypes.CDLL(ctypes.util.find_library("vulkan") or "libvulkan.so.1")
    except OSError:
        return False
    application = _VkApplicationInfo(
        sType=0, pNext=None,
        pApplicationName=b"GhostDownloader", applicationVersion=1,
        pEngineName=b"GhostDownloader", engineVersion=1,
        apiVersion=1 << 22,
    )
    createInfo = _VkInstanceCreateInfo(
        sType=1, pNext=None, flags=0,
        pApplicationInfo=ctypes.pointer(application),
        enabledLayerCount=0, ppEnabledLayerNames=None,
        enabledExtensionCount=0, ppEnabledExtensionNames=None,
    )
    create = library.vkCreateInstance
    create.argtypes = [ctypes.POINTER(_VkInstanceCreateInfo), ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    create.restype = ctypes.c_int
    instance = ctypes.c_void_p()
    if create(ctypes.byref(createInfo), None, ctypes.byref(instance)) != 0:
        return False
    destroy = getattr(library, "vkDestroyInstance", None)
    if destroy is not None:
        destroy.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        destroy(instance, None)
    return True


def _probeRenderBackend(backend: str) -> bool:
    if backend == "d3d12":
        return _hasD3D12()
    if backend == "d3d11":
        return _hasD3D11()
    if backend == "opengl":
        return _hasOpenGLWindows() if sys.platform == "win32" else _hasOpenGLUnix()
    if backend == "vulkan":
        return _hasVulkan()
    if backend == "metal":
        version = platform.mac_ver()[0]
        try:
            major, minor = (int(part) for part in version.split(".")[:2])
        except ValueError:
            return True
        return (major, minor) >= (10, 14)
    return False


def renderBackends() -> tuple[str, ...]:
    return RENDER_BACKENDS.get(sys.platform, ("opengl",))


def renderBackendOptions() -> tuple[str, ...]:
    return (AUTO_BACKEND, *renderBackends())


def defaultRenderBackend() -> str:
    return AUTO_BACKEND


def renderBackendLabel(backend: str) -> str:
    return RENDER_BACKEND_LABELS.get(backend, backend)


@functools.lru_cache(maxsize=1)
def bestRenderBackend() -> str:
    backends = renderBackends()
    for backend in backends:
        if _probeRenderBackend(backend):
            return backend
    return backends[0]


def resolveRenderBackend(backend: str) -> str:
    if backend != AUTO_BACKEND and backend in renderBackends():
        return backend
    return bestRenderBackend()


def applyRenderBackend(backend: str) -> str:
    selected = resolveRenderBackend(backend)
    os.environ["QT_WIDGETS_RHI"] = "1"
    os.environ["QT_WIDGETS_RHI_BACKEND"] = selected
    return selected

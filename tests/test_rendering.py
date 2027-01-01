from __future__ import annotations

import os

import pytest

from app.config.cfg import cfg
from app.platform import rendering


def test_render_backends_follow_platform(monkeypatch):
    monkeypatch.setattr(rendering.sys, "platform", "win32")
    assert rendering.renderBackends() == ("d3d12", "d3d11", "opengl", "vulkan")
    assert rendering.defaultRenderBackend() == "auto"

    monkeypatch.setattr(rendering.sys, "platform", "linux")
    assert rendering.renderBackends() == ("opengl", "vulkan")
    assert rendering.defaultRenderBackend() == "auto"

    monkeypatch.setattr(rendering.sys, "platform", "darwin")
    assert rendering.renderBackends() == ("metal", "opengl")
    assert rendering.defaultRenderBackend() == "auto"


def test_render_backend_labels():
    assert rendering.renderBackendLabel("auto") == "Auto"
    assert rendering.renderBackendLabel("vulkan") == "Vulkan"
    assert rendering.renderBackendLabel("d3d11") == "D3D11"
    assert rendering.renderBackendLabel("d3d12") == "D3D12"
    assert rendering.renderBackendLabel("metal") == "Metal"
    assert rendering.renderBackendLabel("opengl") == "OpenGL"


@pytest.mark.parametrize(
    ("supported", "expected"),
    [
        (("d3d12", "d3d11", "opengl", "vulkan"), "d3d12"),
        (("d3d11", "opengl", "vulkan"), "d3d11"),
        (("opengl", "vulkan"), "opengl"),
        (("vulkan",), "vulkan"),
    ],
)
def test_auto_selects_best_supported_backend(monkeypatch, supported, expected):
    monkeypatch.setattr(rendering.sys, "platform", "win32")
    monkeypatch.setattr(rendering, "_probeRenderBackend", lambda backend: backend in supported)
    rendering.bestRenderBackend.cache_clear()
    try:
        assert rendering.resolveRenderBackend("auto") == expected
    finally:
        rendering.bestRenderBackend.cache_clear()


def test_auto_falls_back_to_platform_order_when_no_probe_succeeds(monkeypatch):
    monkeypatch.setattr(rendering.sys, "platform", "win32")
    monkeypatch.setattr(rendering, "_probeRenderBackend", lambda backend: False)
    rendering.bestRenderBackend.cache_clear()
    try:
        assert rendering.resolveRenderBackend("auto") == "d3d12"
    finally:
        rendering.bestRenderBackend.cache_clear()


def test_explicit_backend_falls_back_when_unsupported_by_platform(monkeypatch):
    monkeypatch.setattr(rendering.sys, "platform", "win32")
    monkeypatch.setattr(rendering, "_probeRenderBackend", lambda backend: backend == "opengl")
    rendering.bestRenderBackend.cache_clear()
    try:
        assert rendering.resolveRenderBackend("opengl") == "opengl"
        assert rendering.resolveRenderBackend("metal") == "opengl"
    finally:
        rendering.bestRenderBackend.cache_clear()


def test_apply_render_backend_sets_environment(monkeypatch):
    monkeypatch.delenv("QT_WIDGETS_RHI", raising=False)
    monkeypatch.delenv("QT_WIDGETS_RHI_BACKEND", raising=False)
    monkeypatch.setattr(rendering.sys, "platform", "win32")
    monkeypatch.setattr(rendering, "_probeRenderBackend", lambda backend: backend == "d3d11")
    rendering.bestRenderBackend.cache_clear()
    try:
        assert rendering.applyRenderBackend("auto") == "d3d11"
        assert os.environ["QT_WIDGETS_RHI"] == "1"
        assert os.environ["QT_WIDGETS_RHI_BACKEND"] == "d3d11"
    finally:
        rendering.bestRenderBackend.cache_clear()


def test_config_uses_platform_backends():
    assert cfg.renderBackend.options == ["auto", *rendering.renderBackends()]
    assert cfg.renderBackend.defaultValue == "auto"
    assert cfg.renderBackend.restart is True
    assert cfg.renderBackend.validator.correct("unknown") == "auto"


def test_market_pack_animation_frame_rate_export():
    from app.platform.windows import setAnimationFrameRate

    setAnimationFrameRate(60)

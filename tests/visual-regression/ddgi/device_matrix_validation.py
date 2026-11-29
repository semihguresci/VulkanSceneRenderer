"""Isolate the Vulkan layer configuration used by DDGI matrix subprocesses."""

from pathlib import Path
import re


VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation"
SETTINGS_FILENAME = "vk_layer_settings.txt"
VALIDATION_INSERTION = re.compile(rf'Insert(?:ed)? (instance|device) layer "{VALIDATION_LAYER}"')
_STATUS_MESSAGES = re.compile(
    r"\[\s*(CURRENT-VALIDATION-ENABLED|WARNING-CreateInstance-status-message)\s*\][^\r\n]*\r?\n"
    r"([^\r\n]+(?:\r?\n[ \t]+[^\r\n]+)*)")
_DISABLED_LAYERS = "VK_LOADER_LAYERS_DISABLE"

# Vulkan layer settings environment variables override the settings file. VVL
# accepts both qualified names and older VK_LAYER_ or unqualified VK_ aliases.
_VVL_SETTINGS = {
    "DEBUG_ACTION", "DISABLES", "DUPLICATE_MESSAGE_LIMIT", "ENABLES", "ENABLE_MESSAGE_LIMIT",
    "LOG_FILENAME", "MESSAGE_ID_FILTER", "PRINTF_ONLY_PRESET", "REPORT_FLAGS", "VALIDATE_CORE", "VALIDATE_SYNC",
}
_INHERITED_OVERRIDES = {
    "VK_INSTANCE_LAYERS", "VK_LAYER_SETTINGS_PATH", "VK_LOADER_DEBUG",
    "VK_LOADER_LAYERS_ALLOW", "VK_LOADER_LAYERS_ENABLE",
} | {f"{prefix}{setting}" for prefix in ("VK_", "VK_LAYER_") for setting in _VVL_SETTINGS}
_VVL_PREFIXES = (
    "VK_KHRONOS_VALIDATION_", "VK_VALIDATION_", "VK_SYNCVAL_", "VK_LAYER_SYNCVAL_",
    "VK_MESSAGE_FORMAT_", "VK_LAYER_MESSAGE_FORMAT_",
)
_SETTINGS = (
    "khronos_validation.validate_core = true\n"
    "khronos_validation.validate_sync = true\n"
    "khronos_validation.report_flags = info,warn,error\n"
    "khronos_validation.debug_action = VK_DBG_LAYER_ACTION_LOG_MSG\n"
    "khronos_validation.log_filename = stdout\n"
)


def clean_validation_environment(environment):
    """Copy the environment without inherited validation forcing or settings."""
    return {key: value for key, value in environment.items()
            if key.upper() not in _INHERITED_OVERRIDES and not key.upper().startswith(_VVL_PREFIXES)}


def timing_environment(environment):
    """Disable Khronos validation while retaining caller layer disable filters."""
    result = clean_validation_environment(environment)
    filters = []
    for key in tuple(result):
        if key.upper() == _DISABLED_LAYERS:
            filters.extend(entry.strip() for entry in result.pop(key).split(",") if entry.strip())
    result[_DISABLED_LAYERS] = ",".join(dict.fromkeys((*filters, VALIDATION_LAYER)))
    result["VK_LOADER_DEBUG"] = "layer"
    return result


def validation_environment(environment, *, layer_dir, settings_dir, force_layer=False):
    """Pin the validation loader and settings, keeping the caller's adapter controls."""
    result = {key: value for key, value in clean_validation_environment(environment).items()
              if key.upper() not in {"VK_LAYER_PATH", "VK_ADD_LAYER_PATH"}}
    result.update(VK_LAYER_PATH=str(Path(layer_dir).resolve()),
                  VK_LAYER_SETTINGS_PATH=str(Path(settings_dir).resolve()), VK_LOADER_DEBUG="layer")
    if any(key.upper() == _DISABLED_LAYERS for key in result):
        # Keep other filters active, including those controlling implicit layers.
        result["VK_LOADER_LAYERS_ALLOW"] = VALIDATION_LAYER
    if force_layer:
        result["VK_INSTANCE_LAYERS"] = VALIDATION_LAYER
    return result


def write_validation_settings(directory):
    """Write the private settings and expose the validation layer's INFO status."""
    path = Path(directory) / SETTINGS_FILENAME
    path.write_text(_SETTINGS, encoding="ascii", newline="\n")
    return path


def require_sync_validation(log):
    """Require each reported instance to attest that SyncVal is active."""
    reports = _STATUS_MESSAGES.findall(log)
    if not reports:
        raise ValueError("The Khronos layer did not report its enabled validation checks")
    for message_id, body in reports:
        lines = body.splitlines()
        if message_id == "CURRENT-VALIDATION-ENABLED":
            enabled = any(line.strip() == "- Synchronization" for line in lines)
        else:
            enabled = any("VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT" in line
                          for line in lines if line.lstrip().startswith("Current Enables:"))
        if not enabled:
            raise ValueError("The Khronos layer reported an instance without synchronization validation")
    return len(reports)


def require_no_validation_layer(log):
    if VALIDATION_INSERTION.search(log):
        raise ValueError("The loader inserted Khronos validation during a validation-free timing run")

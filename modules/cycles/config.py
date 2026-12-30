import os


def can_build(env, platform):
    protocol = os.path.join(os.path.dirname(__file__), "../../../godot-cycles/protocol/gcrs.h")
    supported = platform == "macos" or (platform == "windows" and env["arch"] == "x86_64")
    return supported and env.editor_build and not env["disable_3d"] and os.path.isfile(protocol)


def configure(env):
    pass

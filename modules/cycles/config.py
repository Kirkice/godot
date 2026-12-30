def can_build(env, platform):
    supported = platform == "macos" or (platform == "windows" and env["arch"] == "x86_64")
    return supported and env.editor_build and not env["disable_3d"]


def configure(env):
    pass

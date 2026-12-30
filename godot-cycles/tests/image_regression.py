"""Run the actual editor on the two-card scene, then compare against Blender Cycles."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PROJ = """config_version=5
[application]
config/name="Cycles M8 QA"
[editor_plugins]
enabled=PackedStringArray("res://addons/qa/plugin.cfg")
"""
CFG = """[plugin]
name="Cycles QA"
description="Cycles image regression"
author="GCRS"
version="1"
script="qa.gd"
"""
PLUGIN = """@tool
extends EditorPlugin
var dock
func c(key):
    return dock.find_child(key, true, false)
func until(prefix):
    for i in 1800:
        await get_tree().process_frame
        if c('Status').text.begins_with(prefix):
            return true
    push_error(c('Status').text)
    get_tree().quit(1)
    return false
func _enter_tree():
    run.call_deferred()
func run():
    await get_tree().create_timer(1.4).timeout
    EditorInterface.open_scene_from_path('res://m3_cards.tscn')
    await get_tree().create_timer(.65).timeout
    dock = EditorInterface.get_base_control().find_child('Cycles', true, false)
    dock.open()
    dock.make_visible()
    c('ServerPath').text = OS.get_environment('GCRS_SERVER')
    c('Server').pressed.emit()
    if not await until('Ready'): return
    c('View').select(0)
    c('Width').value = 320
    c('Height').value = 180
    c('Samples').value = 128
    c('Bounces').value = 4
    c('NoiseThreshold').value = 0
    c('Denoise').button_pressed = false
    c('EXRPrecision').select(1)
    for id in [1, int(OS.get_environment('GCRS_GPU'))]:
        var index = c('Device').get_item_index(id)
        if index < 0:
            push_error('Missing device %d' % id)
            get_tree().quit(1)
            return
        c('Device').select(index)
        c('RenderScene').pressed.emit()
        if not await until('Render finished'): return
        c('SaveEXR').pressed.emit()
        var dialog = c('SaveDialog')
        dialog.hide()
        dialog.file_selected.emit(OS.get_environment('GCRS_RESULTS') + '/device_%d.exr' % id)
    get_tree().quit()
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('editor', type=Path, help='standalone Godot editor executable')
    parser.add_argument('server', type=Path)
    parser.add_argument('blender', type=Path)
    parser.add_argument('--gpu', choices=('metal', 'cuda', 'optix'), default='metal')
    args = parser.parse_args()
    gpu = {'metal': 2, 'cuda': 3, 'optix': 4}[args.gpu]
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        project = root / 'project'
        plugin = project / 'addons/qa'
        plugin.mkdir(parents=True)
        editor = root / args.editor.name
        shutil.copy2(args.editor, editor)
        (root / '_sc_').touch()
        (project / 'project.godot').write_text(PROJ)
        (plugin / 'plugin.cfg').write_text(CFG)
        (plugin / 'qa.gd').write_text(PLUGIN)
        shutil.copy2(HERE / 'm3_cards.tscn', project)
        env = dict(os.environ, GCRS_SERVER=str(args.server.resolve()), GCRS_GPU=str(gpu),
                   GCRS_RESULTS=root.as_posix())
        subprocess.run([editor, '--editor', '--single-window', '--path', project], env=env,
                       check=True, timeout=120)
        subprocess.run([args.blender, '-b', '--factory-startup', '--python-exit-code', '1',
                        '-P', HERE / 'compare_m3.py', '--', root / 'device_1.exr',
                        root / f'device_{gpu}.exr'], check=True, timeout=120)


if __name__ == '__main__':
    main()

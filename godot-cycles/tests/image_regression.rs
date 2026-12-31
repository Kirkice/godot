use godot::classes::{
    Button, CheckBox, EditorDock, EditorFileDialog, EditorInterface, EditorPlugin, IEditorPlugin,
    Label, LineEdit, OptionButton, SceneTree, SpinBox,
};
use godot::prelude::*;
use std::env;

struct CyclesQaExtension;

#[gdextension(entry_symbol = gdext_rust_init)]
unsafe impl ExtensionLibrary for CyclesQaExtension {}

#[derive(GodotClass)]
#[class(tool, base=EditorPlugin, init)]
struct CyclesQa {
    base: Base<EditorPlugin>,
}

#[godot_api]
impl IEditorPlugin for CyclesQa {
    fn ready(&mut self) {
        let mut tree = self.base().get_tree();
        godot::task::spawn(async move {
            match run(&mut tree).await {
                Ok(()) => tree.quit(),
                Err(message) => {
                    godot_error!("Cycles QA: {message}");
                    tree.quit_ex().exit_code(1).done();
                }
            }
        });
    }
}

fn child<T: Inherits<Node>>(root: &Node, name: &str) -> Result<Gd<T>, String> {
    root.find_child_ex(name)
        .owned(false)
        .done()
        .and_then(|node| node.try_cast::<T>().ok())
        .ok_or_else(|| format!("Missing or unexpected Cycles control: {name}"))
}

async fn until(tree: &mut Gd<SceneTree>, dock: &EditorDock, prefix: &str) -> Result<(), String> {
    let status = child::<Label>(dock, "Status")?;
    let server = child::<LineEdit>(dock, "ServerPath")?;
    let prefix = GString::from(prefix);
    for _ in 0..1800 {
        tree.signals().process_frame().to_future().await;
        if status.get_text().chars().starts_with(prefix.chars()) {
            return Ok(());
        }
        // The dock unlocks the executable path only when offline or failed.
        if server.is_editable() {
            break;
        }
    }
    Err(format!("Expected {prefix}, got {}", status.get_text()))
}

async fn run(tree: &mut Gd<SceneTree>) -> Result<(), String> {
    let gpu: i32 = env::var("GCRS_GPU").unwrap().parse().unwrap();
    let results = env::var("GCRS_RESULTS").unwrap();
    let server = env::var("GCRS_SERVER").unwrap();

    // Let initial editor import finish, then allow the 3D editor to activate its docks.
    tree.create_timer(1.4).signals().timeout().to_future().await;
    let mut editor = EditorInterface::singleton();
    editor.open_scene_from_path("res://m3_cards.tscn");
    tree.create_timer(0.65).signals().timeout().to_future().await;
    let mut dock = child::<EditorDock>(&editor.get_base_control().unwrap(), "Cycles")?;
    dock.open();
    dock.make_visible();
    child::<LineEdit>(&dock, "ServerPath")?.set_text(&server);
    child::<Button>(&dock, "Server")?.signals().pressed().emit();
    until(tree, &dock, "Ready").await?;

    child::<OptionButton>(&dock, "View")?.select(0);
    for (name, value) in [
        ("Width", 320.0),
        ("Height", 180.0),
        ("Samples", 128.0),
        ("Bounces", 4.0),
        ("NoiseThreshold", 0.0),
    ] {
        child::<SpinBox>(&dock, name)?.set_value(value);
    }
    child::<CheckBox>(&dock, "Denoise")?.set_pressed(false);
    child::<OptionButton>(&dock, "EXRPrecision")?.select(1);
    let mut device = child::<OptionButton>(&dock, "Device")?;
    let mut render = child::<Button>(&dock, "RenderScene")?;
    let mut save = child::<Button>(&dock, "SaveEXR")?;
    let mut dialog = child::<EditorFileDialog>(&dock, "SaveDialog")?;
    for id in [1, gpu] {
        let index = device.get_item_index(id);
        if index < 0 {
            return Err(format!("Missing device {id}"));
        }
        device.select(index);
        render.signals().pressed().emit();
        until(tree, &dock, "Render finished").await?;
        save.signals().pressed().emit();
        dialog.hide();
        let path = format!("{results}/device_{id}.exr");
        dialog.signals().file_selected().emit((&path).into());
        if !std::path::Path::new(&path).is_file() {
            let status = child::<Label>(&dock, "Status")?.get_text();
            return Err(format!("Failed to save {path}: {status}"));
        }
    }
    Ok(())
}

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod bridge;
mod export;
mod serial;

async fn blocking<T: Send + 'static>(
    task: impl FnOnce() -> Result<T, String> + Send + 'static,
) -> Result<T, String> {
    tauri::async_runtime::spawn_blocking(task)
        .await
        .map_err(|e| e.to_string())?
}

fn main() {
    tauri::Builder::default()
        .manage(serial::Ports::default())
        .manage(bridge::Bridge::default())
        .invoke_handler(tauri::generate_handler![
            bridge::bridge_start,
            bridge::bridge_stop,
            bridge::bridge_status,
            bridge::c3_result,
            serial::serial_list,
            serial::serial_open,
            serial::serial_write,
            serial::serial_close,
            export::save_file,
        ])
        .run(tauri::generate_context!())
        .expect("C3Link desktop failed");
}

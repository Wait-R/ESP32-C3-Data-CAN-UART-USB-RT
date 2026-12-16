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
    let mut context = tauri::generate_context!();
    let mut builder = tauri::Builder::default()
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
        ]);
    // The fixed-runtime edition is unpacked into a user-writable directory.
    // Keep its WebView profile and temporary files with the portable copy.
    #[cfg(windows)]
    if matches!(
        context.config().bundle.windows.webview_install_mode,
        tauri::utils::config::WebviewInstallMode::FixedRuntime { .. }
    ) {
        // Prefer the installed, serviced runtime. Some directories allow the
        // app to run but prevent the bundled runtime from creating child processes.
        // Leave Tauri's fixed runtime selection intact on PCs without WebView2.
        if tauri::webview_version().is_ok() {
            context.config_mut().bundle.windows.webview_install_mode =
                tauri::utils::config::WebviewInstallMode::Skip;
        }
        let mut profile = std::env::current_exe().expect("Cannot locate C3Link");
        profile.set_file_name("UserData");
        let temp = profile.join("Temp");
        std::fs::create_dir_all(&temp).expect("Extract C3Link to a writable local folder");
        std::env::set_var("TMP", &temp);
        std::env::set_var("TEMP", &temp);
        let config = &mut context.config_mut().app.windows[0];
        let window = config.clone();
        config.create = false;
        builder = builder.setup(move |app| {
            tauri::WebviewWindowBuilder::from_config(app, &window)?
                .data_directory(profile)
                .build()?;
            Ok(())
        });
    }
    builder.run(context).expect("C3Link desktop failed");
}

use base64::prelude::*;
use tauri::WebviewWindow;

fn filename(name: &str) -> String {
    let safe: String = name
        .chars()
        .map(|ch| {
            if ch.is_control() || r#"\/:*?"<>|"#.contains(ch) {
                '_'
            } else {
                ch
            }
        })
        .take(140)
        .collect();
    let safe = safe.trim_matches(['.', ' ']);
    if safe.is_empty() {
        "C3Link.bin".into()
    } else {
        safe.into()
    }
}

#[cfg(windows)]
fn save_path(window: &WebviewWindow, name: &str) -> Result<Option<std::path::PathBuf>, String> {
    use std::{ffi::OsString, os::windows::ffi::OsStringExt};
    use windows_sys::Win32::UI::Controls::Dialogs::{
        CommDlgExtendedError, GetSaveFileNameW, OFN_EXPLORER, OFN_NOCHANGEDIR, OFN_OVERWRITEPROMPT,
        OFN_PATHMUSTEXIST, OPENFILENAMEW,
    };
    let mut file = vec![0u16; 32768];
    for (slot, ch) in file.iter_mut().zip(filename(name).encode_utf16()) {
        *slot = ch;
    }
    let filter: Vec<_> = "所有文件 (*.*)\0*.*\0\0".encode_utf16().collect();
    let mut dialog = OPENFILENAMEW {
        lStructSize: std::mem::size_of::<OPENFILENAMEW>() as u32,
        hwndOwner: window.hwnd().map_err(|e| e.to_string())?.0,
        lpstrFilter: filter.as_ptr(),
        lpstrFile: file.as_mut_ptr(),
        nMaxFile: file.len() as u32,
        Flags: OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
        ..Default::default()
    };
    // SAFETY: file and filter outlive the modal dialog. No callback is registered.
    if unsafe { GetSaveFileNameW(&mut dialog) } == 0 {
        let error = unsafe { CommDlgExtendedError() };
        return if error == 0 {
            Ok(None)
        } else {
            Err(format!("打开另存为对话框失败，错误码 {error}"))
        };
    }
    let n = file.iter().position(|&c| c == 0).ok_or("文件路径过长")?;
    Ok(Some(OsString::from_wide(&file[..n]).into()))
}

#[cfg(not(windows))]
fn save_path(_: &WebviewWindow, _: &str) -> Result<Option<std::path::PathBuf>, String> {
    Err("本版本仅支持 Windows".into())
}

#[tauri::command]
pub async fn save_file(
    window: WebviewWindow,
    name: String,
    data: String,
) -> Result<Option<String>, String> {
    super::blocking(move || {
        let bytes = BASE64_STANDARD.decode(data).map_err(|_| "文件编码无效")?;
        let Some(path) = save_path(&window, &name)? else {
            return Ok(None);
        };
        std::fs::write(&path, bytes).map_err(|e| format!("保存失败，{e}"))?;
        Ok(Some(path.to_string_lossy().into_owned()))
    })
    .await
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn names_are_only_basename_suggestions() {
        assert_eq!(filename("采样记录-123.csv"), "采样记录-123.csv");
        assert_eq!(filename("..."), "C3Link.bin");
        let clean = filename("C:\\app/foo?\0.txt");
        assert!(!clean.contains(['\0', ':', '\\', '/', '?']));
    }
}

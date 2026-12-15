use serde::Serialize;
use serialport::{DataBits, Parity, SerialPortType, StopBits};
use std::{
    collections::HashMap,
    io::{self, Read, Write},
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc::{self, Receiver, SyncSender},
        Arc, Mutex,
    },
    thread::{self, JoinHandle},
    time::Duration,
};
use tauri::{AppHandle, Emitter, State};

#[derive(Serialize)]
pub struct Port {
    path: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    vid: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pid: Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    serial: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    product: Option<String>,
}

fn port_number(path: &str) -> Option<u32> {
    let n = path.strip_prefix("COM")?;
    if n.starts_with('0') || !n.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    n.parse().ok()
}

#[tauri::command]
pub async fn serial_list() -> Result<Vec<Port>, String> {
    super::blocking(|| {
        let available = serialport::available_ports().map_err(|e| format!("枚举串口失败，{e}"))?;
        let mut ports = Vec::new();
        for info in available {
            let path = info.port_name.to_ascii_uppercase();
            if port_number(&path).is_none() {
                continue;
            }
            let (vid, pid, serial, product) = match info.port_type {
                SerialPortType::UsbPort(u) => (
                    Some(u.vid),
                    Some(u.pid),
                    u.serial_number,
                    u.product.or(u.manufacturer),
                ),
                SerialPortType::BluetoothPort => (None, None, None, Some("蓝牙串口".into())),
                _ => (None, None, None, None),
            };
            ports.push(Port {
                path,
                vid,
                pid,
                serial,
                product,
            });
        }
        ports.sort_by_key(|p| port_number(&p.path));
        ports.dedup_by(|a, b| a.path == b.path);
        Ok(ports)
    })
    .await
}

#[derive(Clone, Serialize)]
struct Rx<'a> {
    path: &'a str,
    data: &'a [u8],
}

#[derive(Clone, Serialize)]
struct Lost<'a> {
    path: &'a str,
    error: String,
}

struct WriteRequest {
    data: Vec<u8>,
    done: SyncSender<Result<(), String>>,
}

struct Connection {
    stop: Arc<AtomicBool>,
    tx: SyncSender<WriteRequest>,
    handle: JoinHandle<()>,
}

#[derive(Clone, Default)]
pub struct Ports(Arc<Mutex<HashMap<String, Connection>>>);

impl Ports {
    fn close(&self, path: &str) -> Result<(), String> {
        let conn = self.0.lock().map_err(|e| e.to_string())?.remove(path);
        if let Some(c) = conn {
            c.stop.store(true, Ordering::Release);
            // The worker owns the handle. Waiting for it allows an immediate reopen.
            c.handle.join().map_err(|_| "串口工作线程已中断")?;
        }
        Ok(())
    }
}

fn builder(
    path: &str,
    baud: u32,
    bits: u8,
    parity: &str,
    stop: u8,
) -> Result<serialport::SerialPortBuilder, String> {
    if port_number(path).is_none() || !(1..=4_000_000).contains(&baud) {
        return Err("端口名称或波特率无效".into());
    }
    let bits = match bits {
        5 => DataBits::Five,
        6 => DataBits::Six,
        7 => DataBits::Seven,
        8 => DataBits::Eight,
        _ => return Err("数据位无效".into()),
    };
    let parity = match parity {
        "none" => Parity::None,
        "even" => Parity::Even,
        "odd" => Parity::Odd,
        _ => return Err("校验位无效".into()),
    };
    let stop = match stop {
        1 => StopBits::One,
        2 => StopBits::Two,
        _ => return Err("停止位无效".into()),
    };
    Ok(serialport::new(path, baud)
        .data_bits(bits)
        .parity(parity)
        .stop_bits(stop)
        .flow_control(serialport::FlowControl::None)
        .timeout(Duration::from_millis(4)))
}

#[cfg(windows)]
fn timeouts(port: &serialport::COMPort, baud: u32) -> Result<(), String> {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Devices::Communication::{SetCommTimeouts, COMMTIMEOUTS};
    // Check RX without blocking an immediately pending write. The worker
    // sleeps on the command queue between polls and wakes up on each send.
    let params = COMMTIMEOUTS {
        ReadIntervalTimeout: u32::MAX,
        ReadTotalTimeoutMultiplier: 0,
        ReadTotalTimeoutConstant: 0,
        WriteTotalTimeoutMultiplier: 12_000u32.div_ceil(baud),
        WriteTotalTimeoutConstant: 300,
    };
    // SAFETY: port owns a valid handle for the duration of this call.
    if unsafe { SetCommTimeouts(port.as_raw_handle(), &params) } == 0 {
        return Err(format!("设置串口超时失败，{}", io::Error::last_os_error()));
    }
    Ok(())
}

// A single worker owns each COM handle. A slow write never holds the registry
// lock, and the worker drains RX even in the middle of a long file transmission.
fn pump(
    device: &mut (impl Read + Write),
    baud: u32,
    queue: Receiver<WriteRequest>,
    stop: &AtomicBool,
    emit: impl Fn(&[u8]) -> io::Result<()>,
) -> io::Result<()> {
    let mut buf = [0u8; 8192];
    let chunk = (baud as usize / 1000).clamp(1, 2048);
    while !stop.load(Ordering::Acquire) {
        match queue.recv_timeout(Duration::from_millis(2)) {
            Ok(task) => {
                for bytes in task.data.chunks(chunk) {
                    if stop.load(Ordering::Acquire) {
                        return Ok(());
                    }
                    if let Err(e) = device.write_all(bytes) {
                        let _ = task.done.send(Err(format!("写入串口失败，{e}")));
                        return Err(e);
                    }
                    read_chunk(device, &mut buf, &emit)?;
                }
                let _ = task.done.send(Ok(()));
            }
            Err(mpsc::RecvTimeoutError::Timeout) => read_chunk(device, &mut buf, &emit)?,
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
        }
    }
    Ok(())
}

fn read_chunk(
    src: &mut dyn Read,
    buf: &mut [u8],
    emit: &impl Fn(&[u8]) -> io::Result<()>,
) -> io::Result<()> {
    match src.read(buf) {
        Ok(0) => Err(io::Error::new(io::ErrorKind::UnexpectedEof, "串口已关闭")),
        Ok(n) => emit(&buf[..n]),
        Err(e)
            if matches!(
                e.kind(),
                io::ErrorKind::TimedOut | io::ErrorKind::Interrupted
            ) =>
        {
            Ok(())
        }
        Err(e) => Err(e),
    }
}

#[tauri::command]
pub async fn serial_open(
    app: AppHandle,
    ports: State<'_, Ports>,
    path: String,
    baud: u32,
    bits: u8,
    parity: String,
    stop: u8,
) -> Result<(), String> {
    let ports = ports.inner().clone();
    super::blocking(move || {
        let mut device = builder(&path, baud, bits, &parity, stop)?
            .open_native()
            .map_err(|e| format!("无法打开 {path}，{e}"))?;
        #[cfg(windows)]
        timeouts(&device, baud)?;
        let mut registry = ports.0.lock().map_err(|e| e.to_string())?;
        if registry.contains_key(&path) {
            return Err(format!("{path} 已打开"));
        }
        let stop = Arc::new(AtomicBool::new(false));
        let signal = stop.clone();
        let registry_ref = ports.clone();
        let name = path.clone();
        let (tx, queue) = mpsc::sync_channel(16);
        let handle = thread::Builder::new()
            .name(format!("serial-{path}"))
            .spawn(move || {
                let result = pump(&mut device, baud, queue, &signal, |data| {
                    if signal.load(Ordering::Acquire) {
                        return Ok(());
                    }
                    app.emit("serial-rx", Rx { path: &name, data })
                        .map_err(io::Error::other)
                });
                drop(device);
                if let Err(error) = result {
                    if let Ok(mut table) = registry_ref.0.lock() {
                        if table
                            .get(&name)
                            .is_some_and(|c| Arc::ptr_eq(&c.stop, &signal))
                        {
                            table.remove(&name);
                            let _ = app.emit(
                                "serial-lost",
                                Lost {
                                    path: &name,
                                    error: error.to_string(),
                                },
                            );
                        }
                    }
                }
            })
            .map_err(|e| e.to_string())?;
        registry.insert(path, Connection { stop, tx, handle });
        Ok(())
    })
    .await
}

#[tauri::command]
pub async fn serial_write(
    ports: State<'_, Ports>,
    path: String,
    data: Vec<u8>,
) -> Result<(), String> {
    let tx = ports
        .0
        .lock()
        .map_err(|e| e.to_string())?
        .get(&path)
        .ok_or("串口未打开")?
        .tx
        .clone();
    let (done, ack) = mpsc::sync_channel(1);
    tx.try_send(WriteRequest { data, done })
        .map_err(|_| "发送队列已满或端口已关闭")?;
    super::blocking(move || ack.recv().map_err(|_| "串口在发送途中已关闭")?).await
}

#[tauri::command]
pub async fn serial_close(ports: State<'_, Ports>, path: String) -> Result<(), String> {
    let ports = ports.inner().clone();
    super::blocking(move || ports.close(&path)).await
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_com_names_and_supported_options() {
        for path in ["COM1", "COM12", "COM123"] {
            assert!(builder(path, 921600, 8, "none", 1).is_ok());
        }
        for path in ["COM", "COM0", "COM01", "\\\\.\\COM1", "COM1.txt", "LPT1"] {
            assert!(builder(path, 115200, 8, "none", 1).is_err());
        }
        assert!(builder("COM1", 0, 8, "none", 1).is_err());
        assert!(builder("COM1", 9600, 7, "odd", 2).is_ok());
        assert!(builder("COM1", 9600, 9, "none", 1).is_err());
        assert!(builder("COM1", 9600, 8, "mark", 1).is_err());
        assert!(builder("COM1", 9600, 8, "none", 3).is_err());
    }

    #[test]
    fn binary_read_emits_only_actual_data() {
        let mut buf = [42; 64];
        let expected = [0, 0xc3, 255, 0];
        read_chunk(&mut expected.as_slice(), &mut buf, &|data| {
            assert_eq!(data, expected);
            Ok(())
        })
        .unwrap();
        assert!(read_chunk(&mut [].as_slice(), &mut buf, &|_| unreachable!()).is_err());
    }

    #[derive(Default)]
    struct Loopback(std::collections::VecDeque<u8>);
    impl Write for Loopback {
        fn write(&mut self, data: &[u8]) -> io::Result<usize> {
            // Exercise OS writes that accept only a few bytes at a time.
            let n = data.len().min(5);
            self.0.extend(&data[..n]);
            Ok(n)
        }
        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }
    impl Read for Loopback {
        fn read(&mut self, data: &mut [u8]) -> io::Result<usize> {
            if self.0.is_empty() {
                return Err(io::ErrorKind::TimedOut.into());
            }
            self.0.read(data)
        }
    }

    #[test]
    fn pump_preserves_order_and_handles_partial_writes() {
        let (tx, queue) = mpsc::sync_channel(2);
        let (done, ack) = mpsc::sync_channel(2);
        let input = (0..=255u8).cycle().take(65536).collect::<Vec<_>>();
        for bytes in input.chunks(32768) {
            tx.send(WriteRequest {
                data: bytes.to_vec(),
                done: done.clone(),
            })
            .unwrap();
        }
        drop(tx);
        drop(done);
        let received = std::cell::RefCell::new(Vec::new());
        pump(
            &mut Loopback::default(),
            921600,
            queue,
            &AtomicBool::new(false),
            |data| {
                received.borrow_mut().extend_from_slice(data);
                Ok(())
            },
        )
        .unwrap();
        assert_eq!(received.into_inner(), input);
        assert_eq!(ack.into_iter().collect::<Vec<_>>(), [Ok(()), Ok(())]);
    }
}

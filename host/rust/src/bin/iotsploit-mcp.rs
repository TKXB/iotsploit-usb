use std::{
    collections::{BTreeMap, HashSet},
    env, fs, io,
    net::SocketAddr,
    path::{Path, PathBuf},
    sync::Arc,
    time::{Duration, Instant},
};

use iotsploit_host::{
    descriptor::{self, Profile},
    session::{Checked, Output, ScpiSession},
    tcp::TcpTransport,
    transport::Transport,
    usbtmc_kernel::UsbtmcKernel,
    Error,
};
use rmcp::{
    handler::server::{router::tool::ToolRouter, wrapper::Parameters},
    model::{CallToolResult, ServerConfig},
    schemars, tool, tool_handler, tool_router,
    transport::stdio_pipes,
    ServerHandler, ServiceExt,
};
use serde::Deserialize;
use serde_json::{json, Value};
use tokio::sync::Semaphore;

const IO_TIMEOUT: Duration = Duration::from_secs(1);
const OPERATION_TIMEOUT: Duration = Duration::from_secs(5);

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Config {
    devices: BTreeMap<String, Device>,
}

#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
enum Connection {
    Tcp,
    Usbtmc,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Device {
    transport: Connection,
    endpoint: String,
    expected_model: String,
    expected_serial: String,
    #[serde(default)]
    gpio_pins: Vec<u32>,
    #[serde(default)]
    led_indices: Vec<u32>,
    #[serde(default)]
    allow_gpio_write: bool,
    #[serde(default)]
    allow_led_write: bool,
}

#[derive(Hash, Eq, PartialEq)]
enum Endpoint {
    Tcp(SocketAddr),
    Usbtmc(PathBuf),
}

struct Target {
    endpoint: Endpoint,
    config: Device,
    in_flight: Arc<Semaphore>,
}

fn tcp_address(endpoint: &str) -> Option<SocketAddr> {
    match endpoint {
        "localhost" | "127.0.0.1" => Some(([127, 0, 0, 1], 5025).into()),
        "::1" | "[::1]" => Some((std::net::Ipv6Addr::LOCALHOST, 5025).into()),
        _ => {
            let address = endpoint
                .strip_prefix("localhost:")
                .map(|port| format!("127.0.0.1:{port}"));
            address
                .as_deref()
                .unwrap_or(endpoint)
                .parse::<SocketAddr>()
                .ok()
                .filter(|addr| addr.ip().is_loopback() && addr.port() != 0)
        }
    }
}

impl Config {
    fn parse(text: &str) -> Result<BTreeMap<String, Arc<Target>>, String> {
        let config: Self = toml::from_str(text).map_err(|error| error.to_string())?;
        let mut targets = BTreeMap::new();
        let mut endpoints = HashSet::new();
        let mut usb_identities = HashSet::new();

        for (alias, config) in config.devices {
            let invalid = |reason| format!("device {alias:?}: {reason}");
            if alias.is_empty()
                || !alias
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b"_-".contains(&b))
            {
                return Err(invalid(
                    "alias must use letters, digits, hyphens or underscores",
                ));
            }
            for field in [&config.expected_model, &config.expected_serial] {
                if field.is_empty() || field.trim() != field || field.contains([',', '\r', '\n']) {
                    return Err(invalid("invalid SCPI model or serial"));
                }
            }

            let endpoint = match config.transport {
                Connection::Tcp => {
                    Endpoint::Tcp(tcp_address(&config.endpoint).ok_or_else(|| {
                        invalid("TCP endpoint must use a loopback address and a valid port")
                    })?)
                }
                Connection::Usbtmc => {
                    let path = Path::new(&config.endpoint);
                    if !path.starts_with("/dev")
                        || path.parent().is_none()
                        || path
                            .components()
                            .any(|part| part == std::path::Component::ParentDir)
                    {
                        return Err(invalid("USBTMC endpoint must be a path under /dev"));
                    }
                    if config.allow_led_write
                        && config.expected_serial == "REPLACE_WITH_BOARD_SERIAL"
                    {
                        return Err(invalid(
                            "replace the example serial before enabling LED writes",
                        ));
                    }
                    if !usb_identities.insert((
                        config.expected_model.clone(),
                        config.expected_serial.clone(),
                    )) {
                        return Err(invalid("duplicate USBTMC identity"));
                    }
                    Endpoint::Usbtmc(path.to_path_buf())
                }
            };
            let demo = matches!(endpoint, Endpoint::Tcp(_)) && config.expected_model == "tcp-demo";
            let board =
                matches!(endpoint, Endpoint::Usbtmc(_)) && config.expected_model == "STM32F4-Disco";
            if ((!config.gpio_pins.is_empty() || config.allow_gpio_write) && !demo)
                || ((!config.led_indices.is_empty() || config.allow_led_write) && !board)
            {
                return Err(invalid(
                    "GPIO requires the TCP demo and LED requires STM32F4 Discovery USBTMC",
                ));
            }
            for (indices, limit) in [(&config.gpio_pins, 32), (&config.led_indices, 4)] {
                if indices.iter().any(|&index| index >= limit)
                    || indices.iter().collect::<HashSet<_>>().len() != indices.len()
                {
                    return Err(invalid("duplicate or out-of-range pin or LED index"));
                }
            }
            if (config.allow_gpio_write && config.gpio_pins.is_empty())
                || (config.allow_led_write && config.led_indices.is_empty())
            {
                return Err(invalid(
                    "a write permission requires at least one approved index",
                ));
            }
            let key = match &endpoint {
                Endpoint::Tcp(address) => Endpoint::Tcp(*address),
                Endpoint::Usbtmc(path) => {
                    // Keep the configured link for hotplug, using its current target for deduplication.
                    Endpoint::Usbtmc(path.canonicalize().unwrap_or_else(|_| path.clone()))
                }
            };
            if !endpoints.insert(key) {
                return Err(invalid("duplicate endpoint"));
            }
            targets.insert(
                alias,
                Arc::new(Target {
                    endpoint,
                    config,
                    in_flight: Arc::new(Semaphore::new(1)),
                }),
            );
        }
        Ok(targets)
    }
}

enum Backend {
    Tcp(TcpTransport),
    Usbtmc {
        device: UsbtmcKernel,
        deadline: Instant,
    },
}

impl Backend {
    fn open(endpoint: &Endpoint, deadline: Instant) -> iotsploit_host::Result<Self> {
        let time_left = deadline.saturating_duration_since(Instant::now());
        if time_left.is_zero() {
            return Err(Error::Timeout);
        }
        match endpoint {
            Endpoint::Tcp(addr) => {
                let mut tcp = TcpTransport::connect(&addr.to_string(), time_left.min(IO_TIMEOUT))?;
                tcp.set_deadline(deadline, IO_TIMEOUT);
                Ok(Self::Tcp(tcp))
            }
            Endpoint::Usbtmc(path) => Ok(Self::Usbtmc {
                device: UsbtmcKernel::open(path)?,
                deadline,
            }),
        }
    }

    fn usb_timeout(device: &UsbtmcKernel, deadline: Instant) -> iotsploit_host::Result<()> {
        let left = deadline
            .saturating_duration_since(Instant::now())
            .min(IO_TIMEOUT);
        // The Linux driver accepts a minimum timeout of 100 ms.
        if left < Duration::from_millis(100) {
            return Err(Error::Timeout);
        }
        device.set_timeout_ms(left.as_millis() as u32)
    }
}

impl Transport for Backend {
    fn write_msg(&mut self, bytes: &[u8]) -> iotsploit_host::Result<()> {
        match self {
            Self::Tcp(tcp) => tcp.write_msg(bytes),
            Self::Usbtmc { device, deadline } => {
                Self::usb_timeout(device, *deadline)?;
                device.write_msg(bytes)
            }
        }
    }

    fn read_msg(&mut self, max_len: usize) -> iotsploit_host::Result<Vec<u8>> {
        match self {
            Self::Tcp(tcp) => tcp.read_msg(max_len),
            Self::Usbtmc { device, deadline } => {
                Self::usb_timeout(device, *deadline)?;
                device.read_msg(max_len)
            }
        }
    }
}

#[derive(Clone, Copy)]
enum Operation {
    ReadGpio,
    SetGpio,
    ReadLed,
    SetLed,
}

impl Operation {
    const ALL: [Self; 4] = [Self::ReadGpio, Self::SetGpio, Self::ReadLed, Self::SetLed];

    fn name(self) -> &'static str {
        match self {
            Self::ReadGpio => "read_gpio",
            Self::SetGpio => "set_gpio",
            Self::ReadLed => "read_led",
            Self::SetLed => "set_led",
        }
    }

    fn indices(self, device: &Device) -> &[u32] {
        match self {
            Self::ReadGpio => &device.gpio_pins,
            Self::SetGpio if device.allow_gpio_write => &device.gpio_pins,
            Self::ReadLed => &device.led_indices,
            Self::SetLed if device.allow_led_write => &device.led_indices,
            _ => &[],
        }
    }

    fn commands(self, profile: &Profile) -> Option<LevelCommands> {
        let pairs: &[LevelCommands] = match self {
            Self::ReadGpio | Self::SetGpio => &[LevelCommands {
                read: "GPIO?",
                write: "GPIO",
            }],
            Self::ReadLed | Self::SetLed => &[
                LevelCommands {
                    read: "LED?",
                    write: "LED",
                },
                // Earlier STM32F4 firmware advertises the indexed aliases.
                LevelCommands {
                    read: "LED:GET?",
                    write: "LED:SET",
                },
            ],
        };
        pairs.iter().copied().find(|pair| {
            supports(profile, pair.read, "query", &["u32"], "u32")
                && (!matches!(self, Self::SetLed | Self::SetGpio)
                    || supports(profile, pair.write, "command", &["u32", "bool"], "none"))
        })
    }
}

#[derive(Clone, Copy)]
struct LevelCommands {
    read: &'static str,
    write: &'static str,
}

fn supports(profile: &Profile, header: &str, kind: &str, types: &[&str], returns: &str) -> bool {
    profile.command(header).is_some_and(|command| {
        command.kind == kind
            && command.returns.as_deref() == Some(returns)
            && command.params.len() == types.len()
            && command
                .params
                .iter()
                .zip(types)
                .all(|(param, ty)| param.required && param.param_type == *ty)
    })
}

struct ToolFailure {
    code: &'static str,
    message: String,
}

type ToolResult<T> = Result<T, ToolFailure>;

impl ToolFailure {
    fn new(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
}

impl From<Error> for ToolFailure {
    fn from(error: Error) -> Self {
        let code = match &error {
            Error::Timeout => "timeout",
            Error::Io(err)
                if matches!(
                    err.kind(),
                    io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock
                ) =>
            {
                "timeout"
            }
            Error::Scpi { .. } | Error::Block(_) => "scpi_response_error",
            _ => "transport_failure",
        };
        Self::new(code, error.to_string())
    }
}

fn checked_output(checked: Checked) -> ToolResult<Output> {
    if let Some(error) = checked.errors.first() {
        return Err(ToolFailure::new(
            "scpi_rejection",
            format!("{} {}", error.code, error.message),
        ));
    }
    Ok(checked.output)
}

fn read_level<T: Transport>(
    session: &mut ScpiSession<T>,
    header: &str,
    index: u32,
) -> ToolResult<bool> {
    if let Output::Text(reply) =
        checked_output(session.send_checked(&format!("{header} {index}"))?)?
    {
        match reply.as_str() {
            "0" => return Ok(false),
            "1" => return Ok(true),
            _ => {}
        }
    }
    Err(ToolFailure::new(
        "scpi_response_error",
        "expected a level of 0 or 1",
    ))
}

fn set_level<T: Transport>(
    session: &mut ScpiSession<T>,
    commands: LevelCommands,
    index: u32,
    value: bool,
) -> ToolResult<bool> {
    let unknown = |error: ToolFailure| {
        ToolFailure::new(
            "write_outcome_unknown",
            format!("could not verify the write: {}", error.message),
        )
    };
    let command = format!("{} {index},{}", commands.write, u8::from(value));
    checked_output(
        session
            .send_checked(&command)
            .map_err(|err| unknown(err.into()))?,
    )?;
    let observed = read_level(session, commands.read, index).map_err(unknown)?;
    if observed != value {
        return Err(ToolFailure::new(
            "verification_failed",
            format!("device reported {observed} after requesting {value}"),
        ));
    }
    Ok(observed)
}

fn verify_identity(session: &mut ScpiSession<Backend>, config: &Device) -> ToolResult<String> {
    let idn = session.idn()?;
    let fields: Vec<_> = idn.split(',').map(str::trim).collect();
    if !matches!(fields.as_slice(), ["IoTSploit", model, serial, version]
        if *model == config.expected_model && *serial == config.expected_serial && !version.is_empty())
    {
        return Err(ToolFailure::new(
            "identity_mismatch",
            "SCPI identity does not match the configured unit",
        ));
    }
    Ok(idn)
}

#[derive(Deserialize, schemars::JsonSchema)]
#[serde(deny_unknown_fields)]
struct DeviceArgs {
    device: String,
}

#[derive(Deserialize, schemars::JsonSchema)]
#[serde(deny_unknown_fields)]
struct PinArgs {
    device: String,
    pin: u32,
}

#[derive(Deserialize, schemars::JsonSchema)]
#[serde(deny_unknown_fields)]
struct SetPinArgs {
    device: String,
    pin: u32,
    value: bool,
}

#[derive(Deserialize, schemars::JsonSchema)]
#[serde(deny_unknown_fields)]
struct LedArgs {
    device: String,
    led: u32,
}

#[derive(Deserialize, schemars::JsonSchema)]
#[serde(deny_unknown_fields)]
struct SetLedArgs {
    device: String,
    led: u32,
    on: bool,
}

struct Bridge {
    tool_router: ToolRouter<Self>,
    targets: BTreeMap<String, Arc<Target>>,
}

impl Bridge {
    async fn on_device(
        &self,
        alias: String,
        operation: Option<(Operation, u32)>,
        call: impl FnOnce(&mut ScpiSession<Backend>, &Device, String) -> ToolResult<Value>
            + Send
            + 'static,
    ) -> CallToolResult {
        let result = self.dispatch(&alias, operation, call).await;
        match result {
            Ok(value) => CallToolResult::structured(json!({ "device": alias, "result": value })),
            Err(error) => CallToolResult::structured_error(json!({
                "device": alias, "code": error.code, "message": error.message,
            })),
        }
    }

    async fn dispatch(
        &self,
        alias: &str,
        operation: Option<(Operation, u32)>,
        call: impl FnOnce(&mut ScpiSession<Backend>, &Device, String) -> ToolResult<Value>
            + Send
            + 'static,
    ) -> ToolResult<Value> {
        let target = self.targets.get(alias).cloned().ok_or_else(|| {
            ToolFailure::new("unknown_device", "use an alias returned by list_devices")
        })?;
        if let Some((action, index)) = operation {
            if !action.indices(&target.config).contains(&index) {
                return Err(ToolFailure::new(
                    "permission_denied",
                    "operation or index is not enabled for this device",
                ));
            }
        }
        let permit =
            target.in_flight.clone().try_acquire_owned().map_err(|_| {
                ToolFailure::new("busy", "another operation is active on this device")
            })?;
        let deadline = Instant::now() + OPERATION_TIMEOUT;
        tokio::task::spawn_blocking(move || {
            let _permit = permit;
            let mut session = ScpiSession::new(Backend::open(&target.endpoint, deadline)?);
            let identity = verify_identity(&mut session, &target.config)?;
            call(&mut session, &target.config, identity)
        })
        .await
        .map_err(|_| ToolFailure::new("internal_error", "device worker failed"))?
    }

    async fn level(
        &self,
        device: String,
        operation: Operation,
        index: u32,
        value: Option<bool>,
    ) -> CallToolResult {
        self.on_device(device, Some((operation, index)), move |session, _, _| {
            let commands = descriptor::fetch_checked(session)?
                .and_then(|profile| operation.commands(&profile))
                .ok_or_else(|| {
                    ToolFailure::new(
                        "unsupported_operation",
                        "live descriptor lacks the required command signatures",
                    )
                })?;
            let observed = match value {
                None => read_level(session, commands.read, index)?,
                Some(value) => set_level(session, commands, index, value)?,
            };
            Ok(json!({ "index": index, "value": observed }))
        })
        .await
    }
}

#[tool_router]
impl Bridge {
    #[tool(description = "List configured SCPI device aliases and transport types")]
    fn list_devices(&self) -> CallToolResult {
        let devices: Vec<_> = self
            .targets
            .iter()
            .map(|(alias, target)| {
                let transport = match target.endpoint {
                    Endpoint::Tcp(_) => "tcp",
                    Endpoint::Usbtmc(_) => "usbtmc",
                };
                json!({ "device": alias, "transport": transport })
            })
            .collect();
        CallToolResult::structured(json!({ "devices": devices }))
    }

    #[tool(
        description = "Report live SCPI device identity, protocol capabilities and available typed operations"
    )]
    async fn get_device_info(&self, Parameters(args): Parameters<DeviceArgs>) -> CallToolResult {
        self.on_device(args.device, None, |session, config, identity| {
            let capabilities = session.caps_checked()?.map(|caps| {
                json!({
                    "protocol_version": caps.proto,
                    "mtu": caps.mtu,
                    "max_block_size": caps.max_block,
                    "feature_flags": caps.features,
                })
            });
            let descriptor = descriptor::fetch_checked(session)?;
            let operations: Vec<_> = Operation::ALL
                .into_iter()
                .filter_map(|operation| {
                    let indices = operation.indices(config);
                    if indices.is_empty()
                        || !descriptor
                            .as_ref()
                            .is_some_and(|profile| operation.commands(profile).is_some())
                    {
                        return None;
                    }
                    Some(json!({ "tool": operation.name(), "indices": indices }))
                })
                .collect();
            Ok(json!({
                "identity": identity, "scpi_capabilities": capabilities,
                "available_operations": operations,
            }))
        })
        .await
    }

    #[tool(description = "Read an approved simulated GPIO pin on the SCPI demo daemon")]
    async fn read_gpio(&self, Parameters(args): Parameters<PinArgs>) -> CallToolResult {
        self.level(args.device, Operation::ReadGpio, args.pin, None)
            .await
    }

    #[tool(description = "Set and verify an approved simulated GPIO pin on the SCPI demo daemon")]
    async fn set_gpio(&self, Parameters(args): Parameters<SetPinArgs>) -> CallToolResult {
        self.level(args.device, Operation::SetGpio, args.pin, Some(args.value))
            .await
    }

    #[tool(description = "Read an approved onboard LED on the STM32F4 Discovery")]
    async fn read_led(&self, Parameters(args): Parameters<LedArgs>) -> CallToolResult {
        self.level(args.device, Operation::ReadLed, args.led, None)
            .await
    }

    #[tool(description = "Set and verify an approved onboard LED on the STM32F4 Discovery")]
    async fn set_led(&self, Parameters(args): Parameters<SetLedArgs>) -> CallToolResult {
        self.level(args.device, Operation::SetLed, args.led, Some(args.on))
            .await
    }
}

#[tool_handler(router = self.tool_router)]
impl ServerHandler for Bridge {
    fn get_info(&self) -> ServerConfig {
        ServerConfig::new(
            rmcp::model::ServerCapabilities::builder()
                .enable_tools()
                .build(),
        )
    }
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut args = env::args_os().skip(1);
    let flag = args.next();
    const USAGE: &str = "Usage: iotsploit-mcp --config <devices.toml>";
    if flag.as_deref() == Some(std::ffi::OsStr::new("--help")) && args.len() == 0 {
        eprintln!("{USAGE}");
        return Ok(());
    }
    let path = args
        .next()
        .filter(|_| flag.as_deref() == Some(std::ffi::OsStr::new("--config")) && args.len() == 0)
        .ok_or(USAGE)?;
    let targets = Config::parse(&fs::read_to_string(path)?)?;
    let server = Bridge {
        targets,
        tool_router: Bridge::tool_router(),
    }
    .serve(stdio_pipes())
    .await?;
    server.waiting().await?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn selects_an_advertised_led_pair_and_checks_signature() {
        let canonical = concat!(
            "CMD LED? kind=query param=led:u32:req returns=u32\n",
            "CMD LED kind=command param=led:u32:req param=value:bool:req returns=none\n",
        );
        let legacy = concat!(
            "CMD LED:GET? kind=query param=index:u32:req returns=u32\n",
            "CMD LED:SET kind=command param=index:u32:req param=value:bool:req returns=none\n",
        );
        for (descriptor, read, write) in
            [(canonical, "LED?", "LED"), (legacy, "LED:GET?", "LED:SET")]
        {
            let profile = descriptor::parse_str(descriptor).unwrap();
            let commands = Operation::SetLed.commands(&profile).unwrap();
            assert_eq!((commands.read, commands.write), (read, write));
        }
        let incompatible = canonical.replace("param=value:bool:req", "param=value:string:req");
        let profile = descriptor::parse_str(&incompatible).unwrap();
        assert!(Operation::SetLed.commands(&profile).is_none());
        assert!(Operation::ReadLed.commands(&profile).is_some());
    }

    #[test]
    fn config_rejects_equivalent_daemon_endpoints() {
        let config = r#"
[devices.a]
transport = "tcp"
endpoint = "localhost"
expected_model = "tcp-demo"
expected_serial = "0001"

[devices.b]
transport = "tcp"
endpoint = "127.0.0.1:5025"
expected_model = "tcp-demo"
expected_serial = "0001"
"#;
        assert!(
            matches!(Config::parse(config), Err(error) if error.contains("duplicate endpoint"))
        );
    }
}

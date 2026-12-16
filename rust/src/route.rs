
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::{Mutex, OnceLock};
use std::time::Duration;

use serde_json::Value;

const DEFAULT_REQUEST_TIMEOUT: Duration = Duration::from_secs(30);

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum RouteKind {
    Http,
    Socks5,
}

#[derive(Clone, PartialEq, Eq)]
pub(crate) struct RouteConfig {
    pub(crate) kind: RouteKind,
    pub(crate) host: String,
    pub(crate) port: u16,
    pub(crate) username: Option<String>,
    pub(crate) password: Option<String>,
}

impl std::fmt::Debug for RouteConfig {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("RouteConfig")
            .field("kind", &self.kind)
            .field("host", &self.host)
            .field("port", &self.port)
            .field("username", &self.username.as_ref().map(|_| "<set>"))
            .field("password", &self.password.as_ref().map(|_| "<redacted>"))
            .finish()
    }
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub(crate) enum RouteState {
    Configured(RouteConfig),
    Unavailable,
}

const MAX_HOST: usize = 253;
const MAX_USERNAME: usize = 256;
const MAX_PASSWORD: usize = 1024;

fn valid_host(host: &str) -> bool {
    if host.is_empty() || host.len() > MAX_HOST {
        return false;
    }
    // A bracketed IPv6 literal, or a name / IPv4 made of host characters
    // only: nothing that could carry a path, userinfo, port or scheme.
    if let Some(inner) = host.strip_prefix('[').and_then(|h| h.strip_suffix(']')) {
        return inner.parse::<std::net::Ipv6Addr>().is_ok();
    }
    host.chars().all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '-')
        && !host.starts_with('-')
        && !host.starts_with('.')
}

fn clean_secret(value: Option<&Value>, max: usize) -> Result<Option<String>, &'static str> {
    match value.and_then(Value::as_str) {
        None | Some("") => Ok(None),
        Some(s) if s.len() > max || s.chars().any(char::is_control) => Err("invalid_credentials"),
        Some(s) => Ok(Some(s.to_owned())),
    }
}

pub(crate) fn parse(json: &str) -> Result<Option<RouteState>, &'static str> {
    let value: Value = serde_json::from_str(json).map_err(|_| "invalid_route")?;
    match value.get("state").and_then(Value::as_str) {
        Some("none") => return Ok(None),
        Some("unavailable") => return Ok(Some(RouteState::Unavailable)),
        Some("configured") => {}
        _ => return Err("invalid_route"),
    }
    let kind = match value.get("kind").and_then(Value::as_str) {
        Some("http") => RouteKind::Http,
        Some("socks5") => RouteKind::Socks5,
        _ => return Err("invalid_route_kind"),
    };
    let host = value.get("host").and_then(Value::as_str).unwrap_or("").trim().to_owned();
    if !valid_host(&host) {
        return Err("invalid_route_host");
    }
    let port = value.get("port").and_then(Value::as_u64).unwrap_or(0);
    if port == 0 || port > u64::from(u16::MAX) {
        return Err("invalid_route_port");
    }
    let username = clean_secret(value.get("username"), MAX_USERNAME)?;
    let password = clean_secret(value.get("password"), MAX_PASSWORD)?;
    if username.is_some() != password.is_some() {
        return Err("invalid_credentials");
    }
    Ok(Some(RouteState::Configured(RouteConfig {
        kind,
        host,
        port: port as u16,
        username,
        password,
    })))
}

pub(crate) fn proxy_url(route: &RouteConfig) -> String {
    let scheme = match route.kind {
        RouteKind::Http => "http",
        RouteKind::Socks5 => "socks5h",
    };
    format!("{scheme}://{}:{}", route.host, route.port)
}

fn client_builder(route: &RouteConfig) -> Result<reqwest::ClientBuilder, &'static str> {
    let mut proxy = reqwest::Proxy::all(proxy_url(route)).map_err(|_| "invalid_route")?;
    if let (Some(user), Some(pass)) = (&route.username, &route.password) {
        proxy = proxy.basic_auth(user, pass);
    }
    Ok(reqwest::Client::builder()
        .user_agent(crate::USER_AGENT)
        .min_tls_version(reqwest::tls::Version::TLS_1_2)
        .timeout(DEFAULT_REQUEST_TIMEOUT)
        // An explicit proxy also turns off the environment's
        // HTTP_PROXY/ALL_PROXY/NO_PROXY handling, so no host is exempted
        // behind the user's back.
        .proxy(proxy)
        // No idle pooling: the proxy must see (and may refuse) every request.
        .pool_max_idle_per_host(0))
}

pub(crate) fn http_client(route: &RouteConfig) -> Result<reqwest::Client, &'static str> {
    client_builder(route)?.build().map_err(|_| "route_client_failed")
}

struct Entry {
    owner: usize,
    state: RouteState,
}

fn registry() -> &'static Mutex<HashMap<PathBuf, Entry>> {
    static REGISTRY: OnceLock<Mutex<HashMap<PathBuf, Entry>>> = OnceLock::new();
    REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

pub(crate) fn key_for(owner: usize, store_path: &Path) -> PathBuf {
    if store_path.as_os_str().is_empty() {
        PathBuf::from(format!("\u{0}lightning-handle-{owner:x}"))
    } else {
        store_path.to_path_buf()
    }
}

pub(crate) fn set(owner: usize, store_path: &Path, state: Option<RouteState>) {
    let key = key_for(owner, store_path);
    let store_path = key.as_path();
    let mut map = registry().lock().unwrap_or_else(|p| p.into_inner());
    match state {
        Some(state) => {
            map.insert(store_path.to_path_buf(), Entry { owner, state });
        }
        // Only the owning handle may clear: another handle for this store
        // applying "no route" must not drop this handle's configured route.
        None => {
            if map.get(store_path).is_some_and(|e| e.owner == owner) {
                map.remove(store_path);
            }
        }
    }
}

pub(crate) fn forget(owner: usize, store_path: &Path) {
    let key = key_for(owner, store_path);
    let store_path = key.as_path();
    let mut map = registry().lock().unwrap_or_else(|p| p.into_inner());
    if map.get(store_path).is_some_and(|e| e.owner == owner) {
        map.remove(store_path);
    }
}

pub(crate) fn lookup(store_path: &Path) -> Option<RouteState> {
    let map = registry().lock().unwrap_or_else(|p| p.into_inner());
    map.get(store_path).map(|e| e.state.clone())
}

pub(crate) fn routed(store_path: &Path) -> bool {
    lookup(store_path).is_some()
}

pub(crate) const ROUTE_UNAVAILABLE: &str =
    "network route unavailable: this account's proxy is configured but cannot be used \
     (its password could not be read, or its settings are invalid); not connecting directly";

pub(crate) fn client_for(store_path: &Path) -> Result<Option<reqwest::Client>, &'static str> {
    match lookup(store_path) {
        None => Ok(None),
        Some(RouteState::Unavailable) => Err(ROUTE_UNAVAILABLE),
        Some(RouteState::Configured(route)) => {
            http_client(&route).map(Some).map_err(|_| ROUTE_UNAVAILABLE)
        }
    }
}

/// Like [`client_for`], unbuilt, for a caller that needs its own policy on top.
pub(crate) fn client_for_builder(
    store_path: &Path,
) -> Result<Option<reqwest::ClientBuilder>, &'static str> {
    match lookup(store_path) {
        None => Ok(None),
        Some(RouteState::Unavailable) => Err(ROUTE_UNAVAILABLE),
        Some(RouteState::Configured(route)) => {
            client_builder(&route).map(Some).map_err(|_| ROUTE_UNAVAILABLE)
        }
    }
}

pub(crate) fn failure_kind_or(route_of: &Path, detail: &str, fallback: &str) -> String {
    failure_kind(route_of, detail)
        .map(str::to_owned)
        .unwrap_or_else(|| fallback.to_owned())
}

pub(crate) const BLOCKED_BY_ROUTE: &str = "blocked_by_route";

pub(crate) fn proxy_reachable(route: &RouteConfig) -> bool {
    use std::net::ToSocketAddrs;
    let host = route
        .host
        .strip_prefix('[')
        .and_then(|h| h.strip_suffix(']'))
        .unwrap_or(&route.host);
    let Ok(addrs) = (host, route.port).to_socket_addrs() else {
        return false;
    };
    addrs
        .into_iter()
        .any(|addr| std::net::TcpStream::connect_timeout(&addr, Duration::from_secs(2)).is_ok())
}

/// Which leg a transport failure died on, for the sign-in error text: the
/// proxy itself, its sign-in, or the server beyond a proxy that answered.
/// One TCP probe of the proxy separates the first from the third; an
/// HTTP-proxy 407 in the error names the second. `None` when no route is
/// set, or the failure is not a transport one at all.
pub(crate) fn failure_kind(route_of: &Path, detail: &str) -> Option<&'static str> {
    match lookup(route_of)? {
        RouteState::Unavailable => Some("route_unavailable"),
        RouteState::Configured(route) => {
            let lc = detail.to_lowercase();
            if lc.contains("proxy") && (lc.contains("407") || lc.contains("authentication")) {
                return Some("proxy_auth_failed");
            }
            if !(lc.contains("error sending request")
                || lc.contains(".well-known")
                || lc.contains("connect")
                || lc.contains("timed out")
                || lc.contains("timeout"))
            {
                return None;
            }
            Some(if proxy_reachable(&route) {
                "server_unreachable_via_proxy"
            } else {
                "proxy_unreachable"
            })
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn configured(json: &str) -> RouteConfig {
        match parse(json).expect("parses").expect("a route") {
            RouteState::Configured(r) => r,
            RouteState::Unavailable => panic!("unavailable"),
        }
    }

    #[test]
    fn none_unavailable_and_configured_parse() {
        assert_eq!(parse(r#"{"state":"none"}"#), Ok(None));
        assert_eq!(parse(r#"{"state":"unavailable"}"#), Ok(Some(RouteState::Unavailable)));
        let r = configured(r#"{"state":"configured","kind":"socks5","host":"127.0.0.1","port":1080}"#);
        assert_eq!(r.kind, RouteKind::Socks5);
        assert_eq!(proxy_url(&r), "socks5h://127.0.0.1:1080");
        let r = configured(r#"{"state":"configured","kind":"http","host":"proxy.example","port":3128}"#);
        assert_eq!(proxy_url(&r), "http://proxy.example:3128");
        let r = configured(r#"{"state":"configured","kind":"http","host":"[::1]","port":8080}"#);
        assert_eq!(proxy_url(&r), "http://[::1]:8080");
    }

    #[test]
    fn invalid_routes_are_refused_never_guessed() {
        for bad in [
            r#"{}"#,
            r#"{"state":"configured","kind":"ftp","host":"h","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"user@h","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"h/path","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"h:80","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"[nope]","port":1}"#,
            r#"{"state":"configured","kind":"http","host":"h","port":0}"#,
            r#"{"state":"configured","kind":"http","host":"h","port":70000}"#,
            r#"{"state":"configured","kind":"http","host":"h","port":1,"username":"u"}"#,
            r#"{"state":"configured","kind":"http","host":"h","port":1,"password":"p"}"#,
            r#"{"state":"configured","kind":"http","host":"h","port":1,"username":"u\n","password":"p"}"#,
            "not json",
        ] {
            assert!(parse(bad).is_err(), "{bad} must be refused");
        }
    }

    #[test]
    fn credentials_never_reach_the_url_or_debug() {
        let r = configured(
            r#"{"state":"configured","kind":"http","host":"h","port":1,"username":"alice","password":"s3cret-pw"}"#,
        );
        assert!(!proxy_url(&r).contains("alice"));
        assert!(!proxy_url(&r).contains("s3cret-pw"));
        let debug = format!("{r:?}");
        assert!(!debug.contains("s3cret-pw") && !debug.contains("alice"), "{debug}");
    }

    #[test]
    fn a_routed_client_builds_for_both_kinds_and_with_auth() {
        for json in [
            r#"{"state":"configured","kind":"http","host":"127.0.0.1","port":3128}"#,
            r#"{"state":"configured","kind":"socks5","host":"127.0.0.1","port":1080}"#,
            r#"{"state":"configured","kind":"socks5","host":"localhost","port":1080,"username":"u","password":"p"}"#,
        ] {
            assert!(http_client(&configured(json)).is_ok(), "{json}");
        }
    }

    #[test]
    fn the_registry_is_per_store_and_per_owner() {
        let a = PathBuf::from("/tmp/route-test-a");
        let b = PathBuf::from("/tmp/route-test-b");
        set(1, &a, Some(RouteState::Unavailable));
        assert!(routed(&a));
        assert!(!routed(&b));
        forget(2, &a);
        assert!(routed(&a));
        set(3, &a, Some(RouteState::Unavailable));
        forget(1, &a);
        assert!(routed(&a));
        set(3, &a, None);
        assert!(!routed(&a));
        set(4, Path::new(""), Some(RouteState::Unavailable));
        assert!(!routed(Path::new("")));
        assert!(routed(&key_for(4, Path::new(""))));
        assert!(!routed(&key_for(5, Path::new(""))));
        assert_ne!(key_for(4, Path::new("")), key_for(5, Path::new("")));
        forget(4, Path::new(""));
        assert!(!routed(&key_for(4, Path::new(""))));
    }

    #[test]
    fn a_store_less_handles_memory_client_follows_its_own_route() {
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        let owner = 0xb007usize;
        set(owner, Path::new(""), Some(RouteState::Unavailable));
        let key = key_for(owner, Path::new(""));
        let refused = rt.block_on(crate::build_memory_client("http://127.0.0.1:9", &key));
        assert_eq!(refused.err().as_deref(), Some(ROUTE_UNAVAILABLE));
        let other = key_for(owner + 1, Path::new(""));
        assert!(matches!(client_for(&other), Ok(None)));
        forget(owner, Path::new(""));
    }

    #[test]
    fn the_client_for_a_store_follows_its_route_and_refuses_an_unusable_one() {
        let none = PathBuf::from("/tmp/route-test-client-none");
        let unusable = PathBuf::from("/tmp/route-test-client-unusable");
        let usable = PathBuf::from("/tmp/route-test-client-usable");
        assert!(matches!(client_for(&none), Ok(None)));
        set(10, &unusable, Some(RouteState::Unavailable));
        assert_eq!(client_for(&unusable).err(), Some(ROUTE_UNAVAILABLE));
        set(11, &usable, parse(r#"{"state":"configured","kind":"http","host":"127.0.0.1","port":3128}"#).unwrap());
        assert!(matches!(client_for(&usable), Ok(Some(_))));
        assert!(!ROUTE_UNAVAILABLE.contains("127.0.0.1"));
        set(10, &unusable, None);
        set(11, &usable, None);
    }

    #[test]
    fn building_a_client_on_an_unusable_route_is_refused() {
        let dir = std::env::temp_dir().join(format!("route-test-build-{}", std::process::id()));
        set(12, &dir, Some(RouteState::Unavailable));
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        let result = rt.block_on(crate::build_client_with(
            crate::HomeserverInput::Url("http://127.0.0.1:9"),
            &dir,
        ));
        set(12, &dir, None);
        let err = result.err().expect("an unusable route refuses the build");
        assert_eq!(err, ROUTE_UNAVAILABLE);
        assert!(!dir.exists(), "no store was created");
    }

    #[test]
    fn the_sdk_log_filter_never_enables_the_http_transport() {
        for requested in [
            "trace",
            "reqwest=trace",
            "hyper_util=trace,hyper=trace,h2=trace",
            "reqwest::connect=trace",
            "hyper_util::client::legacy::connect::proxy=trace",
            "matrix_sdk=trace,reqwest[{x}]=trace",
            " reqwest = trace ",
        ] {
            let clamped = crate::clamp_transport_tracing(requested);
            let filter = tracing_subscriber::EnvFilter::try_new(&clamped).expect("valid filter");
            let shown = filter.to_string();
            for directive in shown.split(',') {
                let target = directive.split(['=', '[']).next().unwrap_or("").trim();
                for t in ["reqwest", "hyper_util", "hyper", "h2"] {
                    if target == t {
                        assert!(directive.trim().ends_with("=off"), "{requested} -> {shown}");
                    }
                    assert!(!target.starts_with(&format!("{t}::")), "{requested} -> {shown}");
                }
            }
            for t in ["reqwest", "hyper_util", "hyper", "h2"] {
                assert!(shown.contains(&format!("{t}=off")), "{requested} -> {shown}");
            }
        }
        assert!(crate::clamp_transport_tracing("matrix_sdk=debug").starts_with("matrix_sdk=debug,"));
    }

    #[test]
    fn failure_kind_names_the_leg_that_failed() {
        let none = PathBuf::from("/tmp/route-test-failure-none");
        let detail = "error sending request for url (http://example.org/.well-known/matrix/client)";
        assert_eq!(failure_kind(&none, detail), None);

        let unusable = PathBuf::from("/tmp/route-test-failure-unusable");
        set(20, &unusable, Some(RouteState::Unavailable));
        assert_eq!(failure_kind(&unusable, detail), Some("route_unavailable"));
        set(20, &unusable, None);

        // A proxy whose port is closed: the proxy leg failed.
        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead_port = dead_listener.local_addr().unwrap().port();
        drop(dead_listener);
        let dead = PathBuf::from("/tmp/route-test-failure-dead");
        set(21, &dead, parse(&format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{dead_port}}}"#
        )).unwrap());
        assert_eq!(failure_kind(&dead, detail), Some("proxy_unreachable"));
        assert_eq!(
            failure_kind(&dead, "proxy connect failed: 407 Proxy Authentication Required"),
            Some("proxy_auth_failed")
        );
        assert_eq!(failure_kind(&dead, "the server returned an error"), None);
        set(21, &dead, None);

        // A proxy that answers TCP but cannot reach the server: the server leg.
        let live = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let live_port = live.local_addr().unwrap().port();
        let alive = PathBuf::from("/tmp/route-test-failure-alive");
        set(22, &alive, parse(&format!(
            r#"{{"state":"configured","kind":"socks5","host":"127.0.0.1","port":{live_port}}}"#
        )).unwrap());
        assert_eq!(
            failure_kind(&alive, detail),
            Some("server_unreachable_via_proxy")
        );
        set(22, &alive, None);
    }

    #[test]
    fn failure_kind_or_keeps_the_fallback_without_a_route_or_transport_failure() {
        let none = PathBuf::from("/tmp/route-test-failure-or-none");
        assert_eq!(
            failure_kind_or(&none, "error sending request", "connect"),
            "connect"
        );
        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead_port = dead_listener.local_addr().unwrap().port();
        drop(dead_listener);
        let dead = PathBuf::from("/tmp/route-test-failure-or-dead");
        set(26, &dead, parse(&format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{dead_port}}}"#
        )).unwrap());
        assert_eq!(
            failure_kind_or(&dead, "error sending request for url (http://example.org/)", "connect"),
            "proxy_unreachable"
        );
        assert_eq!(
            failure_kind_or(&dead, "the server refused the sign-in", "other"),
            "other"
        );
        set(26, &dead, None);
    }

    #[test]
    fn restore_and_discovery_builds_refuse_an_unusable_route_before_any_store() {
        let dir = std::env::temp_dir().join(format!("route-test-restore-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        set(23, &dir, Some(RouteState::Unavailable));
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        let events = std::sync::Arc::new(std::sync::Mutex::new(std::collections::VecDeque::new()));
        let restored = rt.block_on(crate::build_client_for_restore(
            "http://127.0.0.1:9",
            &dir,
            &events,
        ));
        let key = key_for(24, Path::new(""));
        set(24, Path::new(""), Some(RouteState::Unavailable));
        let discovered = rt.block_on(crate::build_memory_client("http://127.0.0.1:9", &key));
        set(23, &dir, None);
        forget(24, Path::new(""));
        assert_eq!(restored.err().as_deref(), Some(ROUTE_UNAVAILABLE));
        assert_eq!(discovered.err().as_deref(), Some(ROUTE_UNAVAILABLE));
        assert!(!dir.exists(), "no store was created for a refused build");
    }

    #[test]
    fn the_login_builder_sends_requests_through_the_configured_proxy() {
        use std::io::{Read, Write};
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let target = listener.local_addr().unwrap();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { continue };
                let mut buf = [0u8; 1024];
                let _ = stream.read(&mut buf);
                let _ = stream.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
        });
        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead = dead_listener.local_addr().unwrap().port();
        std::thread::spawn(move || {
            for stream in dead_listener.incoming() {
                let Ok(stream) = stream else { continue };
                drop(stream);
            }
        });
        let url = format!("http://{target}/");
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();

        let direct_dir =
            std::env::temp_dir().join(format!("route-test-login-direct-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&direct_dir);
        let routed_dir =
            std::env::temp_dir().join(format!("route-test-login-routed-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&routed_dir);
        set(25, &routed_dir, parse(&format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{dead}}}"#
        )).unwrap());
        let direct = rt
            .block_on(crate::build_client_with(crate::HomeserverInput::Url(&url), &direct_dir))
            .expect("the direct build works");
        let routed = rt
            .block_on(crate::build_client_with(crate::HomeserverInput::Url(&url), &routed_dir))
            .expect("the routed build works");
        set(25, &routed_dir, None);
        let target_url = url.clone();
        let control = rt.block_on(async {
            direct.http_client().raw().get(target_url.as_str()).send().await
        });
        assert!(control.is_ok(), "the control: the target answers directly");
        let via_proxy = rt.block_on(async {
            routed.http_client().raw().get(url.as_str()).timeout(Duration::from_secs(5)).send().await
        });
        assert!(
            via_proxy.is_err(),
            "the login-built client must use its proxy, never go direct"
        );
        let _ = std::fs::remove_dir_all(&direct_dir);
        let _ = std::fs::remove_dir_all(&routed_dir);
    }

    #[test]
    fn an_unreachable_proxy_fails_instead_of_going_direct() {
        use std::io::{Read, Write};
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let target = listener.local_addr().unwrap();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { continue };
                let mut buf = [0u8; 1024];
                let _ = stream.read(&mut buf);
                let _ = stream.write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            }
        });
        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead = dead_listener.local_addr().unwrap().port();
        std::thread::spawn(move || {
            for stream in dead_listener.incoming() {
                let Ok(stream) = stream else { continue };
                drop(stream);
            }
        });
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        let url = format!("http://{target}/");

        let direct = reqwest::Client::builder().no_proxy().build().unwrap();
        let control = rt.block_on(async {
            direct.get(&url).timeout(Duration::from_secs(5)).send().await
        });
        assert!(control.is_ok(), "the control: the target answers a direct request");

        for kind in ["socks5", "http"] {
            let client = http_client(&configured(&format!(
                r#"{{"state":"configured","kind":"{kind}","host":"127.0.0.1","port":{dead}}}"#
            )))
            .unwrap();
            let result = rt.block_on(async {
                client.get(&url).timeout(Duration::from_secs(5)).send().await
            });
            assert!(result.is_err(), "{kind}: a dead proxy must not fall back to the direct target");
        }
    }

    #[test]
    fn password_login_goes_through_the_configured_proxy() {
        use std::ffi::{CStr, CString};
        use std::io::{Read, Write};
        use std::sync::Arc;

        fn read_request(stream: &mut std::net::TcpStream) -> Option<(String, Vec<u8>)> {
            let _ = stream.set_read_timeout(Some(Duration::from_secs(10)));
            let mut buf = Vec::new();
            let mut chunk = [0u8; 4096];
            let header_end = loop {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    return None;
                }
                buf.extend_from_slice(&chunk[..n]);
                if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                    break pos + 4;
                }
                if buf.len() > 65536 {
                    return None;
                }
            };
            let head = String::from_utf8_lossy(&buf[..header_end]).into_owned();
            let need = head.lines()
                .find_map(|l| l.to_ascii_lowercase().strip_prefix("content-length:").map(|v| v.trim().to_owned()))
                .and_then(|v| v.parse::<usize>().ok())
                .unwrap_or(0);
            while buf.len() < header_end + need {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    break;
                }
                buf.extend_from_slice(&chunk[..n]);
            }
            let line = head.lines().next().unwrap_or("").to_owned();
            Some((line, buf[header_end..].to_vec()))
        }

        fn respond(stream: &mut std::net::TcpStream, status: &str, body: &str) {
            let text = format!(
                "HTTP/1.1 {status}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(text.as_bytes());
        }

        let hs_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let hs_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let hs_addr = hs_listener.local_addr().unwrap();
        {
            let seen = Arc::clone(&hs_seen);
            std::thread::spawn(move || {
                for stream in hs_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, _)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let target = line.split_whitespace().nth(1).unwrap_or("");
                    let body = if target.contains("/.well-known/matrix/client") {
                        format!(r#"{{"m.homeserver":{{"base_url":"http://{hs_addr}"}}}}"#)
                    } else if target.contains("/_matrix/client/versions") {
                        r#"{"versions":["v1.10","v1.12"],"unstable_features":{}}"#.to_owned()
                    } else if target.contains("/_matrix/client/v3/login") {
                        r#"{"access_token":"syt_test","device_id":"TESTDEV","user_id":"@alice:example.org","refresh_token":"ref_test"}"#.to_owned()
                    } else {
                        "{}".to_owned()
                    };
                    respond(&mut stream, "200 OK", &body);
                }
            });
        }
        let proxy_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let proxy_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let proxy_addr = proxy_listener.local_addr().unwrap();
        {
            let seen = Arc::clone(&proxy_seen);
            std::thread::spawn(move || {
                for stream in proxy_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, body)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let mut parts = line.split_whitespace();
                    let method = parts.next().unwrap_or("").to_owned();
                    let target = parts.next().unwrap_or("").to_owned();
                    if method == "POST" && target.contains("/_matrix/client/v3/login") {
                        let text = "rate limited";
                        let _ = stream.write_all(format!(
                            "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 2\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{text}",
                            text.len()
                        ).as_bytes());
                        continue;
                    }
                    let origin = match target.find("://") {
                        Some(scheme) => match target[scheme + 3..].find('/') {
                            Some(at) => target[scheme + 3 + at..].to_owned(),
                            None => "/".to_owned(),
                        },
                        None => target.clone(),
                    };
                    let Ok(mut up) = std::net::TcpStream::connect(hs_addr) else { continue };
                    let fwd = format!("{method} {origin} HTTP/1.1\r\nHost: {hs_addr}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", body.len());
                    if up.write_all(fwd.as_bytes()).is_err() || up.write_all(&body).is_err() {
                        continue;
                    }
                    let mut relay = Vec::new();
                    let _ = up.read_to_end(&mut relay);
                    let _ = stream.write_all(&relay);
                }
            });
        }
        let homeserver = format!("http://{hs_addr}");

        fn take_ffi(ptr: *mut std::ffi::c_char) -> String {
            if ptr.is_null() {
                return String::new();
            }
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(ptr) };
            s
        }

        fn login_through_route(tag: &str, route_json: String, homeserver: &str) -> Value {
            let dir = std::env::temp_dir().join(format!("route-test-ffi-{tag}-{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&dir);
            std::fs::create_dir_all(&dir).unwrap();
            let store = CString::new(dir.to_string_lossy().as_ref()).unwrap();
            let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
            assert!(!handle.is_null(), "bridge handle for {tag}");
            let route = CString::new(route_json).unwrap();
            let r = take_ffi(unsafe { crate::mx_rust_set_network_route(handle, route.as_ptr()) });
            assert!(r.is_empty(), "set_network_route for {tag}: {r}");
            let hs = CString::new(homeserver).unwrap();
            let user = CString::new("@alice:example.org").unwrap();
            let pass = CString::new("test-password").unwrap();
            let device = CString::new("").unwrap();
            let r = take_ffi(unsafe {
                crate::mx_rust_login(handle, hs.as_ptr(), user.as_ptr(), pass.as_ptr(), device.as_ptr())
            });
            assert!(r.is_empty(), "login dispatch for {tag}: {r}");
            let deadline = std::time::Instant::now() + Duration::from_secs(45);
            let mut found = None;
            while std::time::Instant::now() < deadline {
                let raw = take_ffi(unsafe { crate::mx_rust_poll_event(handle) });
                if !raw.trim().is_empty() {
                    if let Ok(ev) = serde_json::from_str::<Value>(&raw) {
                        if ev["type"] == "login_ok" || ev["type"] == "login_failed" {
                            found = Some(ev);
                            break;
                        }
                    }
                }
                std::thread::sleep(Duration::from_millis(20));
            }
            unsafe { crate::mx_rust_destroy(handle) };
            let _ = std::fs::remove_dir_all(&dir);
            found.unwrap_or_else(|| panic!("no login outcome for {tag} within the deadline"))
        }

        let routed = login_through_route(
            "429",
            format!(r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{}}}"#, proxy_addr.port()),
            &homeserver,
        );
        let proxy_log = proxy_seen.lock().unwrap().clone();
        let hs_log = hs_seen.lock().unwrap().clone();
        assert!(
            proxy_log.iter().any(|l| l.starts_with("POST ") && l.contains("/_matrix/client/v3/login")),
            "the login POST must arrive at the configured proxy\nproxy saw: {proxy_log:?}\nhomeserver saw: {hs_log:?}\noutcome: {routed}"
        );
        assert!(
            !hs_log.iter().any(|l| l.contains("/_matrix/client/v3/login")),
            "the login POST must not reach the homeserver except through the proxy\nhomeserver saw: {hs_log:?}\noutcome: {routed}"
        );
        assert_eq!(routed["type"], "login_failed", "a 429 at /login fails the sign-in: {routed}");
        assert_eq!(
            routed["reason"], "http_429_rate_limited",
            "a bare 429 names the rate limit, not a generic failure: {routed}"
        );

        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead_port = dead_listener.local_addr().unwrap().port();
        drop(dead_listener);
        let dead = login_through_route(
            "dead",
            format!(r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{dead_port}}}"#),
            &homeserver,
        );
        assert_eq!(dead["type"], "login_failed", "a dead proxy fails the sign-in: {dead}");
        assert_eq!(
            dead["reason"], "proxy_unreachable",
            "a dead proxy is named as unreachable, never a generic failure: {dead}"
        );
    }

    #[test]
    fn password_login_survives_retirement_race_and_non_loopback() {
        use std::ffi::{CStr, CString};
        use std::io::{Read, Write};
        use std::sync::Arc;

        fn read_request(stream: &mut std::net::TcpStream) -> Option<(String, Vec<u8>)> {
            let _ = stream.set_read_timeout(Some(Duration::from_secs(10)));
            let mut buf = Vec::new();
            let mut chunk = [0u8; 4096];
            let header_end = loop {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    return None;
                }
                buf.extend_from_slice(&chunk[..n]);
                if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                    break pos + 4;
                }
                if buf.len() > 65536 {
                    return None;
                }
            };
            let head = String::from_utf8_lossy(&buf[..header_end]).into_owned();
            let need = head.lines()
                .find_map(|l| l.to_ascii_lowercase().strip_prefix("content-length:").map(|v| v.trim().to_owned()))
                .and_then(|v| v.parse::<usize>().ok())
                .unwrap_or(0);
            while buf.len() < header_end + need {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    break;
                }
                buf.extend_from_slice(&chunk[..n]);
            }
            let line = head.lines().next().unwrap_or("").to_owned();
            Some((line, buf[header_end..].to_vec()))
        }

        fn lan_ip() -> String {
            let udp = std::net::UdpSocket::bind("0.0.0.0:0").unwrap();
            udp.connect("10.255.255.1:80").unwrap();
            let ip = udp.local_addr().unwrap().ip();
            assert!(!ip.is_loopback(), "expected a non-loopback address, got {ip}");
            ip.to_string()
        }

        let lan = lan_ip();
        let hs_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let hs_listener = std::net::TcpListener::bind("0.0.0.0:0").unwrap();
        let hs_port = hs_listener.local_addr().unwrap().port();
        let hs_fwd = format!("127.0.0.1:{hs_port}");
        let homeserver = format!("http://{lan}:{hs_port}");
        {
            let seen = Arc::clone(&hs_seen);
            let base = homeserver.clone();
            std::thread::spawn(move || {
                for stream in hs_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, _)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let target = line.split_whitespace().nth(1).unwrap_or("");
                    let body = if target.contains("/.well-known/matrix/client") {
                        format!(r#"{{"m.homeserver":{{"base_url":"{base}"}}}}"#)
                    } else if target.contains("/_matrix/client/versions") {
                        r#"{"versions":["v1.10","v1.12"],"unstable_features":{}}"#.to_owned()
                    } else if target.contains("/_matrix/client/v3/login") {
                        r#"{"access_token":"syt_test","device_id":"TESTDEV","user_id":"@alice:example.org","refresh_token":"ref_test"}"#.to_owned()
                    } else {
                        "{}".to_owned()
                    };
                    let _ = stream.write_all(format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                        body.len()
                    ).as_bytes());
                }
            });
        }
        let proxy_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let proxy_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let proxy_addr = proxy_listener.local_addr().unwrap();
        {
            let seen = Arc::clone(&proxy_seen);
            let fwd = hs_fwd.clone();
            std::thread::spawn(move || {
                for stream in proxy_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, body)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let mut parts = line.split_whitespace();
                    let method = parts.next().unwrap_or("").to_owned();
                    let target = parts.next().unwrap_or("").to_owned();
                    if method == "POST" && target.contains("/_matrix/client/v3/login") {
                        let text = "rate limited";
                        let _ = stream.write_all(format!(
                            "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 2\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{text}",
                            text.len()
                        ).as_bytes());
                        continue;
                    }
                    let origin = match target.find("://") {
                        Some(scheme) => match target[scheme + 3..].find('/') {
                            Some(at) => target[scheme + 3 + at..].to_owned(),
                            None => "/".to_owned(),
                        },
                        None => target.clone(),
                    };
                    let Ok(mut up) = std::net::TcpStream::connect(&fwd) else { continue };
                    let fwd_req = format!("{method} {origin} HTTP/1.1\r\nHost: {fwd}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", body.len());
                    if up.write_all(fwd_req.as_bytes()).is_err() || up.write_all(&body).is_err() {
                        continue;
                    }
                    let mut relay = Vec::new();
                    let _ = up.read_to_end(&mut relay);
                    let _ = stream.write_all(&relay);
                }
            });
        }

        fn take_ffi(ptr: *mut std::ffi::c_char) -> String {
            if ptr.is_null() {
                return String::new();
            }
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(ptr) };
            s
        }

        fn create_handle(dir: &std::path::Path) -> *mut std::ffi::c_void {
            std::fs::create_dir_all(dir).unwrap();
            let store = CString::new(dir.to_string_lossy().as_ref()).unwrap();
            let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
            assert!(!handle.is_null(), "bridge handle for {}", dir.display());
            handle
        }

        fn set_route(handle: *mut std::ffi::c_void, json: &str) {
            let route = CString::new(json).unwrap();
            let r = take_ffi(unsafe { crate::mx_rust_set_network_route(handle, route.as_ptr()) });
            assert!(r.is_empty(), "set_network_route: {r}");
        }

        fn run_login(handle: *mut std::ffi::c_void, homeserver: &str) -> Value {
            let hs = CString::new(homeserver).unwrap();
            let user = CString::new("@alice:example.org").unwrap();
            let pass = CString::new("test-password").unwrap();
            let device = CString::new("").unwrap();
            let r = take_ffi(unsafe {
                crate::mx_rust_login(handle, hs.as_ptr(), user.as_ptr(), pass.as_ptr(), device.as_ptr())
            });
            assert!(r.is_empty(), "login dispatch: {r}");
            let deadline = std::time::Instant::now() + Duration::from_secs(45);
            while std::time::Instant::now() < deadline {
                let raw = take_ffi(unsafe { crate::mx_rust_poll_event(handle) });
                if !raw.trim().is_empty() {
                    if let Ok(ev) = serde_json::from_str::<Value>(&raw) {
                        if ev["type"] == "login_ok" || ev["type"] == "login_failed" {
                            return ev;
                        }
                    }
                }
                std::thread::sleep(Duration::from_millis(20));
            }
            panic!("no login outcome within the deadline");
        }

        fn check_proxied(tag: &str, outcome: &Value, proxy_seen: &Arc<Mutex<Vec<String>>>, hs_seen: &Arc<Mutex<Vec<String>>>) {
            let proxy_log = proxy_seen.lock().unwrap().clone();
            let hs_log = hs_seen.lock().unwrap().clone();
            assert!(
                proxy_log.iter().any(|l| l.starts_with("POST ") && l.contains("/_matrix/client/v3/login")),
                "{tag}: the login POST must arrive at the configured proxy\nproxy saw: {proxy_log:?}\nhomeserver saw: {hs_log:?}\noutcome: {outcome}"
            );
            assert!(
                !hs_log.iter().any(|l| l.contains("/_matrix/client/v3/login")),
                "{tag}: the login POST must not reach the homeserver except through the proxy\nhomeserver saw: {hs_log:?}\noutcome: {outcome}"
            );
            assert_eq!(outcome["type"], "login_failed", "{tag}: a 429 at /login fails the sign-in: {outcome}");
            assert_eq!(
                outcome["reason"], "http_429_rate_limited",
                "{tag}: a bare 429 names the rate limit: {outcome}"
            );
        }

        let configured = format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{}}}"#,
            proxy_addr.port()
        );

        // Leg 2: a second handle for the same store applying "no route"
        // must not wipe the route the signing-in handle just set.
        let dir2 = std::env::temp_dir().join(format!("route-test-none-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir2);
        let signing = create_handle(&dir2);
        set_route(signing, &configured);
        let other = create_handle(&dir2);
        set_route(other, r#"{"state":"none"}"#);
        let outcome = run_login(signing, &homeserver);
        check_proxied("second handle clears", &outcome, &proxy_seen, &hs_seen);
        unsafe { crate::mx_rust_destroy(signing) };
        unsafe { crate::mx_rust_destroy(other) };
        let _ = std::fs::remove_dir_all(&dir2);
        proxy_seen.lock().unwrap().clear();
        hs_seen.lock().unwrap().clear();

        // Leg 1: the previous handle for this store is destroyed on another
        // thread while the new handle is created and its route set; the
        // retirement completing after the set must not take the route with it.
        let dir1 = std::env::temp_dir().join(format!("route-test-race-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir1);
        let old = create_handle(&dir1);
        set_route(old, r#"{"state":"none"}"#);
        let old_addr = old as usize;
        let retiring = std::thread::spawn(move || {
            let serial = unsafe { crate::mx_rust_handle_serial(old_addr as *mut std::ffi::c_void) };
            let _ = take_ffi(unsafe {
                crate::mx_rust_destroy_and_report_owned(old_addr as *mut std::ffi::c_void, serial)
            });
        });
        let fresh = create_handle(&dir1);
        set_route(fresh, &configured);
        retiring.join().expect("retirement thread");
        let outcome = run_login(fresh, &homeserver);
        check_proxied("retirement race", &outcome, &proxy_seen, &hs_seen);
        unsafe { crate::mx_rust_destroy(fresh) };
        let _ = std::fs::remove_dir_all(&dir1);
        proxy_seen.lock().unwrap().clear();
        hs_seen.lock().unwrap().clear();

        // Leg 3: dead proxy, non-loopback homeserver.
        let dead_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let dead_port = dead_listener.local_addr().unwrap().port();
        drop(dead_listener);
        let dir3 = std::env::temp_dir().join(format!("route-test-dead-lan-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir3);
        let dead_handle = create_handle(&dir3);
        set_route(dead_handle, &format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{dead_port}}}"#
        ));
        let outcome = run_login(dead_handle, &homeserver);
        assert_eq!(outcome["type"], "login_failed", "dead proxy, LAN homeserver: {outcome}");
        assert_eq!(
            outcome["reason"], "proxy_unreachable",
            "a dead proxy is named as unreachable, never a generic failure: {outcome}"
        );
        unsafe { crate::mx_rust_destroy(dead_handle) };
        let _ = std::fs::remove_dir_all(&dir3);
    }

    #[test]
    fn password_login_retries_after_a_429_through_the_proxy() {
        use std::ffi::{CStr, CString};
        use std::io::{Read, Write};
        use std::sync::Arc;

        fn read_request(stream: &mut std::net::TcpStream) -> Option<(String, Vec<u8>)> {
            let _ = stream.set_read_timeout(Some(Duration::from_secs(10)));
            let mut buf = Vec::new();
            let mut chunk = [0u8; 4096];
            let header_end = loop {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    return None;
                }
                buf.extend_from_slice(&chunk[..n]);
                if let Some(pos) = buf.windows(4).position(|w| w == b"\r\n\r\n") {
                    break pos + 4;
                }
                if buf.len() > 65536 {
                    return None;
                }
            };
            let head = String::from_utf8_lossy(&buf[..header_end]).into_owned();
            let need = head
                .lines()
                .find_map(|l| {
                    l.to_ascii_lowercase()
                        .strip_prefix("content-length:")
                        .map(|v| v.trim().to_owned())
                })
                .and_then(|v| v.parse::<usize>().ok())
                .unwrap_or(0);
            while buf.len() < header_end + need {
                let n = stream.read(&mut chunk).ok()?;
                if n == 0 {
                    break;
                }
                buf.extend_from_slice(&chunk[..n]);
            }
            let line = head.lines().next().unwrap_or("").to_owned();
            Some((line, buf[header_end..].to_vec()))
        }

        fn respond(stream: &mut std::net::TcpStream, status: &str, body: &str) {
            let text = format!(
                "HTTP/1.1 {status}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                body.len()
            );
            let _ = stream.write_all(text.as_bytes());
        }

        let hs_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let login_posts = Arc::new(std::sync::atomic::AtomicUsize::new(0));
        let hs_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let hs_addr = hs_listener.local_addr().unwrap();
        {
            let seen = Arc::clone(&hs_seen);
            let posts = Arc::clone(&login_posts);
            std::thread::spawn(move || {
                for stream in hs_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, _)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let target = line.split_whitespace().nth(1).unwrap_or("");
                    if target.contains("/.well-known/matrix/client") {
                        respond(
                            &mut stream,
                            "200 OK",
                            &format!(r#"{{"m.homeserver":{{"base_url":"http://{hs_addr}"}}}}"#),
                        );
                    } else if target.contains("/_matrix/client/versions") {
                        respond(
                            &mut stream,
                            "200 OK",
                            r#"{"versions":["v1.10","v1.12"],"unstable_features":{}}"#,
                        );
                    } else if target.contains("/_matrix/client/v3/login") {
                        let n = posts.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
                        if n == 0 {
                            respond(
                                &mut stream,
                                "429 Too Many Requests",
                                r#"{"errcode":"M_LIMIT_EXCEEDED","error":"too many","retry_after_ms":1500}"#,
                            );
                        } else {
                            respond(
                                &mut stream,
                                "200 OK",
                                r#"{"access_token":"syt_test","device_id":"TESTDEV","user_id":"@alice:example.org","refresh_token":"ref_test"}"#,
                            );
                        }
                    } else {
                        respond(&mut stream, "200 OK", "{}");
                    }
                }
            });
        }
        let proxy_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let proxy_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let proxy_addr = proxy_listener.local_addr().unwrap();
        {
            let seen = Arc::clone(&proxy_seen);
            std::thread::spawn(move || {
                for stream in proxy_listener.incoming() {
                    let Ok(mut stream) = stream else { continue };
                    let Some((line, body)) = read_request(&mut stream) else { continue };
                    seen.lock().unwrap().push(line.clone());
                    let mut parts = line.split_whitespace();
                    let method = parts.next().unwrap_or("").to_owned();
                    let target = parts.next().unwrap_or("").to_owned();
                    let origin = match target.find("://") {
                        Some(scheme) => match target[scheme + 3..].find('/') {
                            Some(at) => target[scheme + 3 + at..].to_owned(),
                            None => "/".to_owned(),
                        },
                        None => target.clone(),
                    };
                    let Ok(mut up) = std::net::TcpStream::connect(hs_addr) else { continue };
                    let fwd = format!(
                        "{method} {origin} HTTP/1.1\r\nHost: {hs_addr}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
                        body.len()
                    );
                    if up.write_all(fwd.as_bytes()).is_err() || up.write_all(&body).is_err() {
                        continue;
                    }
                    let mut relay = Vec::new();
                    let _ = up.read_to_end(&mut relay);
                    let _ = stream.write_all(&relay);
                }
            });
        }

        fn take_ffi(ptr: *mut std::ffi::c_char) -> String {
            if ptr.is_null() {
                return String::new();
            }
            let s = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(ptr) };
            s
        }

        let dir = std::env::temp_dir().join(format!("route-test-429-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = CString::new(dir.to_string_lossy().as_ref()).unwrap();
        let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
        assert!(!handle.is_null(), "bridge handle");
        let route = CString::new(format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{}}}"#,
            proxy_addr.port()
        ))
        .unwrap();
        let set_result =
            take_ffi(unsafe { crate::mx_rust_set_network_route(handle, route.as_ptr()) });
        assert!(set_result.is_empty(), "set_network_route: {set_result}");
        let homeserver = CString::new(format!("http://{hs_addr}")).unwrap();
        let user = CString::new("@alice:example.org").unwrap();
        let pass = CString::new("test-password").unwrap();
        let device = CString::new("").unwrap();
        let dispatch = take_ffi(unsafe {
            crate::mx_rust_login(
                handle,
                homeserver.as_ptr(),
                user.as_ptr(),
                pass.as_ptr(),
                device.as_ptr(),
            )
        });
        assert!(dispatch.is_empty(), "login dispatch: {dispatch}");
        let deadline = std::time::Instant::now() + Duration::from_secs(45);
        let mut limited_at: Option<std::time::Instant> = None;
        let mut ok_at: Option<std::time::Instant> = None;
        let mut outcome: Option<Value> = None;
        while std::time::Instant::now() < deadline {
            let raw = take_ffi(unsafe { crate::mx_rust_poll_event(handle) });
            if !raw.trim().is_empty() {
                if let Ok(ev) = serde_json::from_str::<Value>(&raw) {
                    if ev["type"] == "login_rate_limited" {
                        assert_eq!(ev["retry_after_ms"], 1500, "the server's hint: {ev}");
                        limited_at = Some(std::time::Instant::now());
                    } else if ev["type"] == "login_ok" || ev["type"] == "login_failed" {
                        ok_at = Some(std::time::Instant::now());
                        outcome = Some(ev);
                        break;
                    }
                }
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        unsafe { crate::mx_rust_destroy(handle) };
        let _ = std::fs::remove_dir_all(&dir);
        let outcome = outcome.expect("a login outcome within the deadline");
        let limited_at = limited_at.expect("a login_rate_limited event before the retry");
        assert_eq!(outcome["type"], "login_ok", "the retry signs in: {outcome}");
        assert!(
            ok_at.unwrap().duration_since(limited_at) >= Duration::from_millis(1400),
            "the retry went before the server's wait elapsed"
        );
        assert_eq!(
            login_posts.load(std::sync::atomic::Ordering::SeqCst),
            2,
            "one 429, one retry"
        );
        let proxy_log = proxy_seen.lock().unwrap().clone();
        assert_eq!(
            proxy_log
                .iter()
                .filter(|l| l.starts_with("POST ") && l.contains("/_matrix/client/v3/login"))
                .count(),
            2,
            "both login POSTs went through the proxy\nproxy saw: {proxy_log:?}"
        );
    }

    #[test]
    fn password_login_reaches_a_single_request_proxy() {
        use std::ffi::{CStr, CString};
        use std::io::{BufRead, BufReader, Read, Write};
        use std::sync::Arc;

        fn hs_serve(stream: std::net::TcpStream, seen: Arc<Mutex<Vec<String>>>) {
            let _ = stream.set_read_timeout(Some(Duration::from_secs(15)));
            let Ok(mut writer) = stream.try_clone() else { return };
            let mut reader = BufReader::new(stream);
            loop {
                let mut first = String::new();
                match reader.read_line(&mut first) {
                    Ok(0) | Err(_) => return,
                    _ => {}
                }
                if first.trim().is_empty() {
                    continue;
                }
                let request_line = first.trim_end().to_owned();
                seen.lock().unwrap().push(request_line.clone());
                let mut content_length = 0usize;
                let mut chunked = false;
                loop {
                    let mut header = String::new();
                    match reader.read_line(&mut header) {
                        Ok(0) | Err(_) => return,
                        _ => {}
                    }
                    let lower = header.trim_end().to_ascii_lowercase();
                    if lower.is_empty() {
                        break;
                    }
                    if let Some(value) = lower.strip_prefix("content-length:") {
                        content_length = value.trim().parse().unwrap_or(0);
                    }
                    if lower.starts_with("transfer-encoding:") && lower.contains("chunked") {
                        chunked = true;
                    }
                }
                if chunked {
                    loop {
                        let mut size_line = String::new();
                        if reader.read_line(&mut size_line).is_err() {
                            return;
                        }
                        let size = usize::from_str_radix(
                            size_line.trim().split(';').next().unwrap_or("0"),
                            16,
                        )
                        .unwrap_or(0);
                        if size == 0 {
                            loop {
                                let mut trailer = String::new();
                                match reader.read_line(&mut trailer) {
                                    Ok(0) | Err(_) => return,
                                    _ => {}
                                }
                                if trailer.trim().is_empty() {
                                    break;
                                }
                            }
                            break;
                        }
                        let mut sink = vec![0u8; size + 2];
                        if reader.read_exact(&mut sink).is_err() {
                            return;
                        }
                    }
                } else if content_length > 0 {
                    let mut sink = vec![0u8; content_length];
                    if reader.read_exact(&mut sink).is_err() {
                        return;
                    }
                }
                let target = request_line.split_whitespace().nth(1).unwrap_or("");
                let (status, body) = if target.contains("/.well-known/matrix/client") {
                    ("404 Not Found", "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no well-known\"}")
                } else if target.contains("/_matrix/client/versions") {
                    ("200 OK", "{\"versions\":[\"v1.12\"],\"unstable_features\":{}}")
                } else if target.contains("/_matrix/client/v3/login") {
                    (
                        "200 OK",
                        "{\"access_token\":\"syt_test\",\"device_id\":\"TESTDEV\",\
                         \"user_id\":\"@alice:example.org\",\"refresh_token\":\"ref_test\"}",
                    )
                } else {
                    ("200 OK", "{}")
                };
                let response = format!(
                    "HTTP/1.1 {status}\r\nContent-Type: application/json\r\n\
                     Content-Length: {}\r\n\r\n{body}",
                    body.len()
                );
                if writer.write_all(response.as_bytes()).is_err() {
                    return;
                }
                let _ = writer.flush();
            }
        }

        fn proxy_serve(
            mut client: std::net::TcpStream,
            hs_port: u16,
            seen: Arc<Mutex<Vec<String>>>,
        ) {
            let _ = client.set_read_timeout(Some(Duration::from_secs(15)));
            let mut data = Vec::new();
            let mut chunk = [0u8; 4096];
            let header_end = loop {
                match client.read(&mut chunk) {
                    Ok(0) | Err(_) => return,
                    Ok(n) => data.extend_from_slice(&chunk[..n]),
                }
                if let Some(pos) = data.windows(4).position(|w| w == b"\r\n\r\n") {
                    break pos + 4;
                }
                if data.len() > 65536 {
                    return;
                }
            };
            let head = String::from_utf8_lossy(&data[..header_end]).into_owned();
            let line = head.lines().next().unwrap_or("").to_owned();
            seen.lock().unwrap().push(line.clone());
            let mut parts = line.split_whitespace();
            let method = parts.next().unwrap_or("").to_owned();
            let target = parts.next().unwrap_or("").to_owned();
            if method == "POST" && target.contains("/login") {
                let text = "rate limited";
                let _ = client.write_all(
                    format!(
                        "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 2\r\n\
                         Content-Length: {}\r\nConnection: close\r\n\r\n{text}",
                        text.len()
                    )
                    .as_bytes(),
                );
                return;
            }
            let origin = match target.find("://") {
                Some(scheme) => match target[scheme + 3..].find('/') {
                    Some(at) => target[scheme + 3 + at..].to_owned(),
                    None => "/".to_owned(),
                },
                None => target.clone(),
            };
            let Ok(mut up) = std::net::TcpStream::connect(("127.0.0.1", hs_port)) else {
                return;
            };
            let rest: Vec<&str> = head.lines().skip(1).collect();
            let new_head = format!("{method} {origin} HTTP/1.1\r\n{}\r\n\r\n", rest.join("\r\n"));
            if up.write_all(new_head.as_bytes()).is_err()
                || up.write_all(&data[header_end..]).is_err()
            {
                return;
            }
            let Ok(mut c2) = client.try_clone() else { return };
            let Ok(mut u2) = up.try_clone() else { return };
            std::thread::spawn(move || {
                let _ = std::io::copy(&mut c2, &mut u2);
                let _ = u2.shutdown(std::net::Shutdown::Write);
            });
            let _ = std::io::copy(&mut up, &mut client);
        }

        let hs_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let hs_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let hs_port = hs_listener.local_addr().unwrap().port();
        {
            let seen = Arc::clone(&hs_seen);
            std::thread::spawn(move || {
                for stream in hs_listener.incoming() {
                    let Ok(stream) = stream else { continue };
                    let seen = Arc::clone(&seen);
                    std::thread::spawn(move || hs_serve(stream, seen));
                }
            });
        }
        let proxy_seen = Arc::new(Mutex::new(Vec::<String>::new()));
        let proxy_listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let proxy_port = proxy_listener.local_addr().unwrap().port();
        {
            let seen = Arc::clone(&proxy_seen);
            std::thread::spawn(move || {
                for stream in proxy_listener.incoming() {
                    let Ok(stream) = stream else { continue };
                    let seen = Arc::clone(&seen);
                    std::thread::spawn(move || proxy_serve(stream, hs_port, seen));
                }
            });
        }

        fn take_ffi(ptr: *mut std::ffi::c_char) -> String {
            if ptr.is_null() {
                return String::new();
            }
            let text = unsafe { CStr::from_ptr(ptr) }.to_string_lossy().into_owned();
            unsafe { crate::mx_rust_free_cstring(ptr) };
            text
        }

        let dir = std::env::temp_dir().join(format!("route-test-single-proxy-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let store = CString::new(dir.to_string_lossy().as_ref()).unwrap();
        let handle = unsafe { crate::mx_rust_create(store.as_ptr()) };
        assert!(!handle.is_null(), "bridge handle");
        let route = CString::new(format!(
            r#"{{"state":"configured","kind":"http","host":"127.0.0.1","port":{proxy_port}}}"#
        ))
        .unwrap();
        let set_result = take_ffi(unsafe { crate::mx_rust_set_network_route(handle, route.as_ptr()) });
        assert!(set_result.is_empty(), "set_network_route: {set_result}");
        let homeserver = CString::new(format!("http://127.0.0.1:{hs_port}")).unwrap();
        let user = CString::new("@alice:example.org").unwrap();
        let pass = CString::new("test-password").unwrap();
        let device = CString::new("").unwrap();
        let dispatch = take_ffi(unsafe {
            crate::mx_rust_login(handle, homeserver.as_ptr(), user.as_ptr(), pass.as_ptr(), device.as_ptr())
        });
        assert!(dispatch.is_empty(), "login dispatch: {dispatch}");
        let deadline = std::time::Instant::now() + Duration::from_secs(45);
        let mut outcome = None;
        while std::time::Instant::now() < deadline {
            let raw = take_ffi(unsafe { crate::mx_rust_poll_event(handle) });
            if !raw.trim().is_empty() {
                if let Ok(event) = serde_json::from_str::<Value>(&raw) {
                    if event["type"] == "login_ok" || event["type"] == "login_failed" {
                        outcome = Some(event);
                        break;
                    }
                }
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        unsafe { crate::mx_rust_destroy(handle) };
        let _ = std::fs::remove_dir_all(&dir);
        let outcome = outcome.expect("a login outcome within the deadline");
        let proxy_log = proxy_seen.lock().unwrap().clone();
        let hs_log = hs_seen.lock().unwrap().clone();
        assert!(
            proxy_log.iter().any(|l| l.starts_with("POST ") && l.contains("/_matrix/client/v3/login")),
            "the login POST must arrive at the proxy as its own request\nproxy saw: {proxy_log:?}\nhomeserver saw: {hs_log:?}\noutcome: {outcome}"
        );
        assert!(
            !hs_log.iter().any(|l| l.contains("/_matrix/client/v3/login")),
            "the login POST must not reach the homeserver except through the proxy\nhomeserver saw: {hs_log:?}\noutcome: {outcome}"
        );
        assert_eq!(outcome["type"], "login_failed", "a 429 at /login fails the sign-in: {outcome}");
        assert_eq!(
            outcome["reason"], "http_429_rate_limited",
            "a bare 429 names the rate limit: {outcome}"
        );
    }
}

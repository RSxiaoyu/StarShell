//! Native HTTPS `apt` engine for Ubuntu Ports (`noble`, `main universe`) inside StarShell sysroot.

use std::collections::{HashMap, HashSet, VecDeque};
use std::ffi::CString;
use std::fs;
use std::io::{Cursor, Read};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::path::{Path, PathBuf};

use flate2::read::MultiGzDecoder;
use ruzstd::StreamingDecoder as ZstdDecoder;
use thiserror::Error;

struct OhosResolver;

impl ureq::Resolver for OhosResolver {
    fn resolve(&self, netloc: &str) -> std::io::Result<Vec<SocketAddr>> {
        let (host, port_str) = netloc.rsplit_once(':').ok_or_else(|| {
            std::io::Error::new(std::io::ErrorKind::InvalidInput, "missing port in netloc")
        })?;
        let host = host.trim_start_matches('[').trim_end_matches(']');
        let port: u16 = port_str.parse().map_err(|e| {
            std::io::Error::new(std::io::ErrorKind::InvalidInput, format!("bad port: {e}"))
        })?;
        if let Ok(ip) = host.parse::<IpAddr>() {
            return Ok(vec![SocketAddr::new(ip, port)]);
        }

        let c_host = CString::new(host)?;
        let c_port = CString::new(port_str)?;
        unsafe {
            let mut hints: libc::addrinfo = std::mem::zeroed();
            hints.ai_family = libc::AF_UNSPEC;
            hints.ai_socktype = libc::SOCK_STREAM;
            hints.ai_flags = 0; // OHOS netsys rejects AI_ADDRCONFIG/etc. with EAI_BADFLAGS
            let mut res: *mut libc::addrinfo = std::ptr::null_mut();
            let rc = libc::getaddrinfo(c_host.as_ptr(), c_port.as_ptr(), &hints, &mut res);
            if rc != 0 {
                let msg = std::ffi::CStr::from_ptr(libc::gai_strerror(rc))
                    .to_string_lossy()
                    .into_owned();
                return Err(std::io::Error::other(format!(
                    "getaddrinfo({netloc}): {msg}"
                )));
            }
            let mut addrs = Vec::new();
            let mut cur = res;
            while !cur.is_null() {
                let ai = &*cur;
                if !ai.ai_addr.is_null() {
                    if ai.ai_family == libc::AF_INET {
                        let sa = &*(ai.ai_addr as *const libc::sockaddr_in);
                        let ip = Ipv4Addr::from(u32::from_be(sa.sin_addr.s_addr));
                        addrs.push(SocketAddr::new(IpAddr::V4(ip), port));
                    } else if ai.ai_family == libc::AF_INET6 {
                        let sa = &*(ai.ai_addr as *const libc::sockaddr_in6);
                        let ip = Ipv6Addr::from(sa.sin6_addr.s6_addr);
                        addrs.push(SocketAddr::new(IpAddr::V6(ip), port));
                    }
                }
                cur = ai.ai_next;
            }
            libc::freeaddrinfo(res);
            if addrs.is_empty() {
                return Err(std::io::Error::other(format!("no addresses for {netloc}")));
            }
            Ok(addrs)
        }
    }
}

fn http_agent() -> ureq::Agent {
    ureq::AgentBuilder::new().resolver(OhosResolver).build()
}

/// Default Ubuntu Ports mirror (TUNA).
pub const DEFAULT_MIRROR: &str = "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports";
pub const DEFAULT_SUITE: &str = "noble";
pub const DEFAULT_ARCH: &str = "arm64";

/// Packages excluded to preserve StarShell's patched fileless-mapping `libc`/`libstdc++` ABI.
pub const EXCLUDED_PACKAGES: &[&str] = &[
    "libc6",
    "libc6-dev",
    "libgcc-s1",
    "libstdc++6",
    "libcrypt1",
    "gcc-14-base",
];

#[derive(Debug, Error)]
pub enum AptError {
    #[error("HTTP request failed: {0}")]
    Http(String),
    #[error("package not found: {0}")]
    PackageNotFound(String),
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
}

/// Parsed Debian package index entry.
#[derive(Debug, Clone)]
pub struct PackageEntry {
    pub name: String,
    pub version: String,
    pub filename: String,
    pub depends: Vec<Vec<String>>,
}

/// Native HTTPS `apt` client bound to `$BSH_SYSROOT`.
pub struct AptClient {
    sysroot: PathBuf,
    mirror: String,
    suite: String,
    index: HashMap<String, PackageEntry>,
    provides: HashMap<String, Vec<String>>,
    excluded: HashSet<&'static str>,
}

impl AptClient {
    pub fn new(sysroot: impl AsRef<Path>) -> Self {
        Self {
            sysroot: sysroot.as_ref().to_path_buf(),
            mirror: DEFAULT_MIRROR.to_string(),
            suite: DEFAULT_SUITE.to_string(),
            index: HashMap::new(),
            provides: HashMap::new(),
            excluded: EXCLUDED_PACKAGES.iter().copied().collect(),
        }
    }

    /// Downloads and parses `main` and `universe` `Packages.gz` into memory.
    pub fn update(&mut self) -> Result<usize, AptError> {
        self.index.clear();
        self.provides.clear();
        let agent = http_agent();
        for component in ["main", "universe"] {
            let url = format!(
                "{}/dists/{}/{}/binary-{}/Packages.gz",
                self.mirror, self.suite, component, DEFAULT_ARCH
            );
            let resp = agent
                .get(&url)
                .call()
                .map_err(|e| AptError::Http(format!("{url}: {e}")))?;
            let mut gz_bytes = Vec::new();
            resp.into_reader().read_to_end(&mut gz_bytes)?;
            let mut decompressed = String::new();
            MultiGzDecoder::new(Cursor::new(gz_bytes)).read_to_string(&mut decompressed)?;
            self.parse_packages(&decompressed);
        }
        Ok(self.index.len())
    }

    fn parse_dep_list(raw: &str, out: &mut Vec<Vec<String>>) {
        for part in raw.split(',') {
            let mut alts = Vec::new();
            for alt in part.split('|') {
                let pkg = alt
                    .split_whitespace()
                    .next()
                    .unwrap_or("")
                    .split(':')
                    .next()
                    .unwrap_or("");
                if !pkg.is_empty() {
                    alts.push(pkg.to_string());
                }
            }
            if !alts.is_empty() {
                out.push(alts);
            }
        }
    }

    fn parse_packages(&mut self, text: &str) {
        for stanza in text.split("\n\n") {
            let mut name = None;
            let mut version = None;
            let mut filename = None;
            let mut depends = Vec::new();
            let mut provides_list = Vec::new();

            for line in stanza.lines() {
                if let Some(v) = line.strip_prefix("Package: ") {
                    name = Some(v.trim().to_string());
                } else if let Some(v) = line.strip_prefix("Version: ") {
                    version = Some(v.trim().to_string());
                } else if let Some(v) = line.strip_prefix("Filename: ") {
                    filename = Some(v.trim().to_string());
                } else if let Some(v) = line.strip_prefix("Depends: ") {
                    Self::parse_dep_list(v, &mut depends);
                } else if let Some(v) = line.strip_prefix("Pre-Depends: ") {
                    Self::parse_dep_list(v, &mut depends);
                } else if let Some(v) = line.strip_prefix("Provides: ") {
                    for part in v.split(',') {
                        let virt = part
                            .split_whitespace()
                            .next()
                            .unwrap_or("")
                            .split(':')
                            .next()
                            .unwrap_or("");
                        if !virt.is_empty() {
                            provides_list.push(virt.to_string());
                        }
                    }
                }
            }

            if let (Some(n), Some(ver), Some(file)) = (name, version, filename) {
                for virt in provides_list {
                    self.provides.entry(virt).or_default().push(n.clone());
                }
                self.index.insert(
                    n.clone(),
                    PackageEntry {
                        name: n,
                        version: ver,
                        filename: file,
                        depends,
                    },
                );
            }
        }
    }

    fn resolve_provider<'a>(&'a self, pkg: &'a str) -> Option<&'a str> {
        if self.excluded.contains(pkg) || self.index.contains_key(pkg) {
            return Some(pkg);
        }
        if let Some(providers) = self.provides.get(pkg) {
            for p in providers {
                if self.excluded.contains(p.as_str()) || self.index.contains_key(p) {
                    return Some(p.as_str());
                }
            }
        }
        None
    }

    /// Resolves transitive dependencies (skipping `EXCLUDED_PACKAGES`, resolving `Provides` & `Pre-Depends`).
    pub fn resolve_deps(&self, roots: &[&str]) -> Result<Vec<PackageEntry>, AptError> {
        let mut queue: VecDeque<String> = roots.iter().map(|s| (*s).to_string()).collect();
        let mut seen = HashSet::new();
        let mut result = Vec::new();

        while let Some(raw_pkg) = queue.pop_front() {
            let pkg = self
                .resolve_provider(&raw_pkg)
                .map(str::to_string)
                .ok_or_else(|| AptError::PackageNotFound(raw_pkg.clone()))?;
            if self.excluded.contains(pkg.as_str()) || !seen.insert(pkg.clone()) {
                continue;
            }
            let entry = self
                .index
                .get(&pkg)
                .ok_or_else(|| AptError::PackageNotFound(pkg.clone()))?;
            for alts in &entry.depends {
                if alts
                    .iter()
                    .any(|a| self.excluded.contains(a.as_str()) || seen.contains(a))
                {
                    continue;
                }
                let chosen = alts
                    .iter()
                    .find_map(|a| self.resolve_provider(a))
                    .unwrap_or_else(|| alts[0].as_str());
                if !self.excluded.contains(chosen) && !seen.contains(chosen) {
                    queue.push_back(chosen.to_string());
                }
            }
            result.push(entry.clone());
        }
        Ok(result)
    }

    /// Downloads `.deb`, extracts `data.tar.{zst,xz,gz}` into `sysroot`, and compensates symlinks.
    pub fn install_deb(&self, entry: &PackageEntry) -> Result<(), AptError> {
        let url = format!("{}/{}", self.mirror, entry.filename);
        let resp = http_agent()
            .get(&url)
            .call()
            .map_err(|e| AptError::Http(format!("{url}: {e}")))?;
        let mut deb_bytes = Vec::new();
        resp.into_reader().read_to_end(&mut deb_bytes)?;

        let mut archive = ar::Archive::new(Cursor::new(deb_bytes));
        while let Some(Ok(mut member)) = archive.next_entry() {
            let name = String::from_utf8_lossy(member.header().identifier()).into_owned();
            if name.starts_with("data.tar") {
                let mut data = Vec::new();
                member.read_to_end(&mut data)?;
                if name.ends_with(".zst") {
                    let dec = ZstdDecoder::new(Cursor::new(data))
                        .map_err(|e| AptError::Http(format!("zstd decode: {e}")))?;
                    self.unpack_tar(dec)?;
                } else if name.ends_with(".xz") {
                    let mut decompressed = Vec::new();
                    lzma_rs::xz_decompress(&mut Cursor::new(data), &mut decompressed)
                        .map_err(|e| AptError::Http(format!("xz decode: {e}")))?;
                    self.unpack_tar(Cursor::new(decompressed))?;
                } else if name.ends_with(".gz") {
                    let dec = MultiGzDecoder::new(Cursor::new(data));
                    self.unpack_tar(dec)?;
                } else {
                    self.unpack_tar(Cursor::new(data))?;
                }
                break;
            }
        }
        Ok(())
    }

    fn unpack_tar<R: Read>(&self, reader: R) -> Result<(), AptError> {
        let mut tar = tar::Archive::new(reader);
        let mut deferred_links: Vec<(PathBuf, PathBuf)> = Vec::new();

        for item in tar.entries()? {
            let mut entry = item?;
            let rel = entry.path()?.to_path_buf();
            let clean_rel = rel.strip_prefix("./").unwrap_or(&rel);
            let dst = self.sysroot.join(clean_rel);

            if entry.header().entry_type().is_symlink() {
                if let Some(target) = entry.link_name()? {
                    deferred_links.push((dst, target.into_owned()));
                }
                continue;
            }

            if let Some(parent) = dst.parent() {
                fs::create_dir_all(parent)?;
            }
            if entry.header().entry_type().is_dir() {
                fs::create_dir_all(&dst)?;
            } else {
                entry.unpack(&dst)?;
            }
        }

        /* Compensate symlinks when kernel symlink() is EACCES in HarmonyOS sandbox */
        let mut pending = deferred_links;
        for _pass in 0..8 {
            if pending.is_empty() {
                break;
            }
            let mut next_pending = Vec::new();
            let mut progressed = false;
            for (link_path, target) in pending {
                if let Some(parent) = link_path.parent() {
                    let _ = fs::create_dir_all(parent);
                    let resolved = if target.is_absolute() {
                        self.sysroot.join(target.strip_prefix("/").unwrap_or(&target))
                    } else {
                        parent.join(&target)
                    };
                    if resolved.is_file() {
                        if !link_path.exists() {
                            let _ = fs::copy(&resolved, &link_path);
                        }
                        progressed = true;
                    } else {
                        next_pending.push((link_path, target));
                    }
                }
            }
            pending = next_pending;
            if !progressed {
                break;
            }
        }
        for (link_path, target) in pending {
            let sidecar = PathBuf::from(format!("{}.starshell_sym", link_path.display()));
            let _ = fs::write(sidecar, format!("STARSHELL_SYM:{}", target.display()));
        }
        Ok(())
    }
}

/// C ABI entry point invoked by `procmgr` / `exec_shim` (`libapt.so:starshell_apt_main`).
///
/// # Safety
/// `argv` must point to at least `argc` valid C string pointers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn starshell_apt_main(
    argc: core::ffi::c_int,
    argv: *const *const core::ffi::c_char,
) -> core::ffi::c_int {
    let mut args = Vec::new();
    for i in 0..argc {
        let ptr = unsafe { *argv.add(i as usize) };
        if !ptr.is_null() {
            let s = unsafe { core::ffi::CStr::from_ptr(ptr) }
                .to_string_lossy()
                .into_owned();
            args.push(s);
        }
    }

    let sysroot = std::env::var("STARSHELL_SYSROOT")
        .unwrap_or_else(|_| "/data/storage/el2/base/haps/entry/files/sysroot".to_string());
    let mut client = AptClient::new(&sysroot);

    let subcmd = args.get(1).map(String::as_str).unwrap_or("help");
    match subcmd {
        "update" => {
            println!("Get:1 {DEFAULT_MIRROR} {DEFAULT_SUITE} main/universe [arm64]");
            match client.update() {
                Ok(count) => {
                    println!("Fetched {count} packages from Ubuntu Ports ({DEFAULT_SUITE}).");
                    0
                }
                Err(e) => {
                    eprintln!("E: apt update failed: {e}");
                    1
                }
            }
        }
        "install" => {
            let targets: Vec<&str> = args.iter().skip(2).map(String::as_str).collect();
            if targets.is_empty() {
                eprintln!("Usage: apt install <pkg>...");
                return 1;
            }
            if let Err(e) = client.update() {
                eprintln!("E: index refresh failed: {e}");
                return 1;
            }
            match client.resolve_deps(&targets) {
                Ok(plan) => {
                    println!("Installing {} package(s) -> {sysroot}", plan.len());
                    for pkg in &plan {
                        println!("Unpacking {} ({}) ...", pkg.name, pkg.version);
                        if let Err(e) = client.install_deb(pkg) {
                            eprintln!("E: failed {}: {e}", pkg.name);
                            return 1;
                        }
                    }
                    println!("Done.");
                    0
                }
                Err(e) => {
                    eprintln!("E: dependency resolution failed: {e}");
                    1
                }
            }
        }
        _ => {
            println!("StarShell apt (Ubuntu Ports {DEFAULT_SUITE} arm64)\nUsage: apt update | apt install <pkg>...");
            0
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn excludes_base_abi_packages_and_resolves_deps() {
        let mut client = AptClient::new("/tmp/starshell_sysroot");
        client.parse_packages(
            "Package: htop\nVersion: 3.3.0\nFilename: pool/main/h/htop.deb\nDepends: libc6 (>= 2.38), libncursesw6 | libncurses6\n\n\
             Package: libncursesw6\nVersion: 6.4\nFilename: pool/main/n/ncurses.deb\nDepends: libc6\n",
        );
        let plan = client.resolve_deps(&["htop"]).expect("resolve htop");
        let names: Vec<&str> = plan.iter().map(|p| p.name.as_str()).collect();
        assert_eq!(names, vec!["htop", "libncursesw6"]);
        assert!(!names.contains(&"libc6"));
    }

    #[test]
    fn resolves_provides_t64_predepends_and_alternatives() {
        let mut client = AptClient::new("/tmp/starshell_sysroot");
        client.parse_packages(
            "Package: app\nVersion: 1.0\nFilename: pool/a.deb\nPre-Depends: libfoo\nDepends: missing-alt | libcurl3-gnutls\n\n\
             Package: libfoot64\nVersion: 1.0\nFilename: pool/f.deb\nProvides: libfoo\n\n\
             Package: libcurl3t64-gnutls\nVersion: 8.5\nFilename: pool/c.deb\nProvides: libcurl3-gnutls\nDepends: libnghttp2-14\n\n\
             Package: libnghttp2-14\nVersion: 1.59\nFilename: pool/n.deb\nDepends: libc6\n",
        );
        let plan = client.resolve_deps(&["app"]).expect("resolve app");
        let names: Vec<&str> = plan.iter().map(|p| p.name.as_str()).collect();
        assert_eq!(names, vec!["app", "libfoot64", "libcurl3t64-gnutls", "libnghttp2-14"]);
    }
}

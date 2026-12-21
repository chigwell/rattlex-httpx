"""Issue throwaway server certificates. All keys stay in the temporary directory."""

from pathlib import Path
import ssl
import subprocess


def certificates(directory: Path) -> dict[str, ssl.SSLContext]:
    def openssl(*args):
        subprocess.run(["openssl", *args], cwd=directory, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)

    key = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes"]
    for name in ("trusted", "other"):
        openssl("req", "-x509", *key, "-days", "1", "-subj", f"/CN={name}",
                "-addext", "basicConstraints=critical,CA:TRUE",
                "-keyout", f"{name}.key", "-out", f"{name}.pem")

    # Explicit validity dates work across OpenSSL versions without changing the clock.
    (directory / "index").touch()
    (directory / "serial").write_text("01\n")
    (directory / "ca.cnf").write_text("""[ca]
default_ca = test
[test]
database = index
new_certs_dir = .
serial = serial
default_md = sha256
default_days = 1
policy = policy
[policy]
commonName = supplied
[valid]
subjectAltName = IP:127.0.0.1
extendedKeyUsage = serverAuth
[wrong]
subjectAltName = DNS:wrong.invalid
extendedKeyUsage = serverAuth
""")
    contexts = {}
    for identity in ("h2", "h1", "untrusted", "expired", "wrong"):
        issuer = "other" if identity == "untrusted" else "trusted"
        openssl("req", "-new", *key, "-subj", f"/CN={identity}",
                "-keyout", "server.key", "-out", "server.csr")
        dates = (["-startdate", "200101000000Z", "-enddate", "200102000000Z"]
                 if identity == "expired" else [])
        openssl("ca", "-batch", "-notext", "-config", "ca.cnf",
                "-in", "server.csr", "-out", "server.pem", "-cert", f"{issuer}.pem",
                "-keyfile", f"{issuer}.key", *dates, "-extensions",
                "wrong" if identity == "wrong" else "valid")
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(directory / "server.pem", directory / "server.key")
        context.set_alpn_protocols(["h2", "http/1.1"] if identity == "h2" else ["http/1.1"])
        contexts[identity] = context
    return contexts

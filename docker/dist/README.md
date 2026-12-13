# Docker containers for Gfarm developers

## Prerequisite

- Install `docker compose` ([Ubuntu](https://docs.docker.com/engine/install/ubuntu/) | [CentOS](https://docs.docker.com/engine/install/centos/)) and `make`.

- Rootful Docker access without `sudo`: add `$USER` to the `docker` group with
  `sudo usermod -aG docker $USER`. This grants root-equivalent control of the
  host to that user. Log out and back in for the group change to take effect.

- Clone Gfarm
```
   % git clone https://github.com/oss-tsukuba/gfarm.git
```

## Proxy configuration (optional)

If you are in a proxy environment, configure proxy-related
environment variables before pulling Docker images or executing
Docker-related commands such as `minica.sh`, `docker compose build`,
or `docker compose up`.

The following environment variables are required in a proxy environment.

`PROXY_HOST` and `PROXY_PORT` are used for the `jwt-server`
related Docker images, and in this case `jwt-server`,
`jwt-server2`, and `keycloak` must be included in
`no_proxy`/`NO_PROXY`.

Example:

    % export PROXY_HOST=proxy.example.com
    % export PROXY_PORT=8080

    % export http_proxy=http://${PROXY_HOST}:${PROXY_PORT}
    % export https_proxy=http://${PROXY_HOST}:${PROXY_PORT}
    % export HTTP_PROXY=http://${PROXY_HOST}:${PROXY_PORT}
    % export HTTPS_PROXY=http://${PROXY_HOST}:${PROXY_PORT}

    % export no_proxy=localhost,127.0.0.1,jwt-server,jwt-server2,keycloak
    % export NO_PROXY=localhost,127.0.0.1,jwt-server,jwt-server2,keycloak

If Docker daemon proxy configuration is required, create a systemd
drop-in file.

    % sudo mkdir -p /etc/systemd/system/docker.service.d

    % sudo vi /etc/systemd/system/docker.service.d/http-proxy.conf

Example:

    [Service]
    Environment="http_proxy=..."
    Environment="https_proxy=..."
    Environment="HTTP_PROXY=..."
    Environment="HTTPS_PROXY=..."
    Environment="no_proxy=localhost,127.0.0.1,jwt-server,jwt-server2,keycloak"
    Environment="NO_PROXY=localhost,127.0.0.1,jwt-server,jwt-server2,keycloak"

Reload systemd configuration and restart Docker.

    % sudo systemctl daemon-reload
    % sudo systemctl restart docker

If Docker client proxy configuration is required, create
`~/.docker/config.json`.

    % mkdir -p ~/.docker

    % vi ~/.docker/config.json

Example:

    {
      "proxies": {
        "default": {
          "httpProxy": "...",
          "httpsProxy": "...",
          "noProxy": "localhost,127.0.0.1,jwt-server,jwt-server2,keycloak"
        }
      }
    }


## Explore on virtual clusters by VS Code dev containers

This section is an option only for VS Code users.

- Open gfarm/ directory
- Open Terminal -> New Terminal
```
   % cd docker/dist
   % sh ./minica.sh
```
- Install VS Code and Dev Containers extension
- Open a command palette with Ctrl+Shift+P and run "Dev Containers: Rebuild and Reopen in Container".
- Open Terminal -> New Terminal
```
   % cd docker/dist
```
- follow the instructions below after "(in a container)"

## Explore on virtual clusters

Supported `DIST` values are listed in `batchtest.sh`; each value selects the
matching directory under `docker/dist`. Docker Compose defaults to `ubuntu`.
`all-rpm.sh` runs the RPM package installation path from `all.sh`.

    % cd gfarm/docker/dist
    % sh ./minica.sh
    % DIST=ubuntu docker compose build --build-arg UID=$(id -u) c1
    % DIST=ubuntu docker compose up -d
    % make          # login to a container

    (in a container)
    % sh ./all.sh
    % Ctrl-D

    % make down-dist

`make down-dist` retains Gfarm data. Use `make down-dist-v` to remove it. See
[Retain Gfarm data across distributions](#retain-gfarm-data-across-distributions).

Stale build artifacts can cause link errors during `all.sh`. `git clean -dxf`
removes all untracked and ignored files from the checkout. Preview the removal
first and run the cleanup only if every listed file is disposable.

    % cd ~/gfarm
    % git clean -ndxf
    % git clean -dxf

### Retain Gfarm data across distributions

- Storage:
  - Each node has a separate spool volume.
  - PostgreSQL data and gfmd journals use per-node metadata volumes.
- Stop and reset targets:
  - `down-dist` and `down-dist-v` remove orphaned Compose containers.
  - In `docker/dist`, `make down` exits with a hint to run `make down-dist` or
    `make down-all`.
  - Shared `gfarm_net` remains while another Compose stack uses it.
  - `make dump-metadata`: saves configured metadata as root-only SQL files
    under `/home/$USER/local/gfarm-metadata-backup/` in the shared `local`
    Docker volume. Gfarm clients must be stopped; active `gfmd` services are
    stopped and restarted while containers stay running.
  - `make down-dist`: with Gfarm clients stopped, saves metadata, stops active
    `gfmd` services before dumping, then stops `c*`, removes
    metadata volumes, and retains spools and dumps. A dump failure aborts
    before shutdown and restarts any `gfmd` services it stopped.
  - `make down-dist-v`: stops `c*`, removes Gfarm spools, metadata volumes, and
    saved dumps; it keeps shared `local` and JWT data.
  - `make down-all`: saves/stops Gfarm, stops JWT Server, then retries network
    cleanup. JWT volumes, spools, and metadata dumps remain.
  - `make down-all-v`: stops JWT Server, then removes Gfarm data, shared
    `local`, and JWT volumes.
- Distribution switch:
  - To rerun `all.sh` or switch `DIST`, run `make down-dist`, build and start
    the target, then run `sh ./all.sh`.
  - `all.sh` rebuilds system configuration and restores metadata before
    starting `gfsd`; without a dump, fresh metadata volumes are initialized.
  - `sh ./all.sh init` clears metadata, spools, and saved dumps for its mode.
  - `unconfig.sh` leaves spools and saved dumps. Manual edits to generated
    configuration files are not retained.
  - Logical dumps avoid sharing PostgreSQL data directories. Restore to an
    older PostgreSQL release is not guaranteed.

Compose sends `SIGTERM` and waits up to `COMPOSE_DOWN_TIMEOUT` seconds before
sending `SIGKILL` (default `2`; use `0` to skip the grace period).

When you change the source code, execute `docker/dist/install.sh` in the top source directory and `restart.sh`.

When you install Gfarm by `all.sh`, `regress.sh` and `failover.sh` are available for tests.
`regress.sh` runs the regression test with the root privilege on c1 and the one as a user on c2.  To run only one of them, specify `root` or `user` as an argument.

## For OAuth authentication

For Docker-based `gfarm-http-gateway` checks, see [http-gateway/README.md](http-gateway/README.md).

View JWT Server and Keycloak access logs with `docker compose logs -f jwt-server-front jwt-server-back keycloak` from `docker/dist/jwt-server`.

### Initialize both JWT Servers

Run once on first setup with empty database volumes (`make init` builds the images with cache, initializes both databases, and configures Keycloak; run `make build` beforehand if you need a `--no-cache` rebuild):

    % cd jwt-server
    % make init
    % docker compose up -d
    % cd ..

- `make init`: builds images (with cache) and initializes both databases and Keycloak.
- Keycloak client: registers the `http-gw` HTTP and HTTPS redirect URIs from `setup-keycloak/keycloak-config.yaml`.
- `make setup` is retired; batch tests initialize the JWT Server stack with `make init`.
- Later startup: `docker compose up -d` starts all initialized services.

### Initialize JWT Server 1 only

Use this setup for GitHub Actions and environments that need only JWT Server 1:

- First setup with an empty database volume: `make init-jwt-server1` (builds images with cache, initializes `jwt-server-db`, and configures Keycloak)
- Start or restart: `docker compose up -d jwt-server-front`

### Startup behavior

- Readiness: each JWT Server backend waits for MariaDB and Keycloak on every start.
- Keycloak not yet configured: the Keycloak OIDC discovery URL returns an error until `make init` creates the HPCI realm. A backend started before that exits after `JWT_SERVER_DEPENDENCY_WAIT_TIMEOUT_SECONDS`, so run `make init` before `docker compose up -d`.
- Initialization containers: stop after setup; `make down` removes them with the Compose services while preserving volumes.
- Volume reset: `make down-v` (or `make -C jwt-server down-v`) runs `docker compose down -v --remove-orphans`, removing the JWT Server database and Keycloak volumes.

Wait settings can be overridden with environment variables:

| Variable | Default | Purpose |
|---|---:|---|
| `JWT_SERVER_DEPENDENCY_WAIT_INTERVAL_SECONDS` | `2` | Delay between Keycloak readiness checks |
| `JWT_SERVER_DEPENDENCY_WAIT_TIMEOUT_SECONDS` | `300` | Maximum wait for dependencies |
| `JWT_SERVER_OIDC_DISCOVERY_URL` | `https://keycloak:8443/auth/realms/HPCI/.well-known/openid-configuration` | Keycloak OIDC discovery URL |
| `MYSQL_WAIT_INTERVAL_SECONDS` | `2` | Delay between MariaDB readiness checks |
| `MYSQL_WAIT_TIMEOUT_SECONDS` | `300` | Maximum wait for MariaDB |
| `MARIADB_ADMIN_CONNECT_TIMEOUT_SECONDS` | `2` | Per-check MariaDB connection timeout |

The ports of the remote desktop (13389) and the http proxy (13128) are published on 127.0.0.1 of the host where Docker containers for Gfarm is running, because ports published by Docker bypass the firewall of the host.  To use them from another host, forward the ports by ssh, and specify localhost as follows.

    % ssh -L 13389:127.0.0.1:13389 -L 13128:127.0.0.1:13128 (the host where Docker containers for Gfarm is running)

- connect remote desktop to localhost:13389
- login ubuntu/ubuntu
- launch Firefox (or Chromium (/rdesktop/chromium-start.sh))
- open a terminal
- execute `/rdesktop/install-ca-for-browser.sh` (rdesktop profiles only)
- close Firefox
- launch Firefox
- connect to https://jwt-server/ by Firefox
- (Automatically redirect to https://keycloak:8443/)
- login user1/PASSWORD
- click "Generate and Store a JSON Web Token" button
- user name and passphrase are displayed

```
(in a host)
% make          # login to a container
(in a container at docker/dist/)
% jwt-agent -s https://jwt-server/ -l user1
Passphrase: (paste the passphrase displayed)
% gfuser -A $(id -un) SASL user1
% sh edconf.sh oauth2
```

### Use http proxy instead of remote desktop

- proxy server settings for any web browser on your desktop
  - protocol: HTTP
  - server: localhost
  - port: 13128
- connect to https://jwt-server/ by web browser
- If you trust `minica/minica.pem`, your browser accepts any certificate signed
  by `minica/minica-key.pem`. Do so only on a trusted dev host; prefer the
  isolated rdesktop browser profile.

## Renew minica certificates

Run from `docker/dist` on the host.

```
(in a host)
% make down-dist
% sh ./minica.sh --update
% cd jwt-server
% make down
% make up
% cd ..
```

`make down` and `make up` restart JWT Server and Keycloak while preserving their
database volumes. Then rebuild and start the `c*` containers with the selected
`DIST`, log in, and run `all.sh` so they trust the new CA and restore metadata.
`make down-dist` preserves Gfarm data during this update.
See [Explore on virtual clusters](#explore-on-virtual-clusters).

## For HPCI Storage

    execute all.sh or all-rpm.sh
    % sh ./hpci.sh
    % mv ~/.globus ~/.globus.bak
    % export GFARM_CONFIG_FILE=$HOME/.gfarm2rc.hpci
    % jwt-agent -s https://elpis.hpci.nii.ac.jp/ -l HPCI_ID

To execute gfperf, execute the following after editing at least $PROJ and $HPCI\_ID

    % myproxy-logon -s portal.hpci.nii.ac.jp -t 168 -l HPCI-ID
    % sh gfperf.sh

## Batch tests

Build and test the default distribution matrix, or pass one or more supported
`DIST` values to select the images to test.

Run from a host terminal in `docker/dist`:

    % sh ./batchtest.sh [retain-data] [REGRESSION_OPTION] [DIST ...]

Regression logs are stored in `gfarm/build/regress`.

- Cleanup: batchtest stops JWT Server before Gfarm at startup and after success,
  removes Gfarm data and JWT volumes, and retains shared `local`. On failure,
  final cleanup is skipped and services or partial data may remain.
- Do not run batchtest if you need to keep existing data. JWT Server and Keycloak
  are initialized again for each batch.

Options:

- Without `retain-data` or a regression option, batchtest uses `min`.
- Regression options use the full cluster because their checks connect to
  c6-c8.
- `DIST`: select one or more distributions from the supported values above.
- Regression options: `regress`, `regress_full`, `regress_gfarm2fs`, or
  `regress_gfarm2fs_full`. Use `regress_full` to run the full authentication
  regression tests.
- `retain-data`: requires two different `DIST` values in source-to-target order.
  It uses the full cluster, compares `/batchtest-data-persistence` with
  `gfexport` after the switch, and removes the fixture on success.

Example migration check:

    % sh ./batchtest.sh retain-data rockylinux9 ubuntu

## Sanitizer test

### ASAN/LSAN/UBSAN test

    (in a container)
    % sh ./all.sh asan clean
    % sh ./regress.sh
    % sh ./restart.sh
    ... and check /var/tmp/gfarm.log.{a,l,ub}san.* on host c{1..8}

### TSAN test

    (in a host)
    % sudo sysctl -w kernel.randomize_va_space=0

    (in a container)
    % sh ./all.sh tsan clean
    % sh ./regress.sh
    % sh ./restart.sh
    ... and check /var/tmp/gfarm.log.tsan.* on host c{1..8}

If ASLR is not disabled on the host, `all.sh tsan clean` fails in configure with "cannot run C compiled programs", and config.log in the build directory shows "FATAL: ThreadSanitizer: unexpected memory mapping".  The sysctl setting is reset when the host (or WSL) restarts, so check it by `cat /proc/sys/kernel/randomize_va_space` (it should be 0) before the TSAN test.

## Create RPM packages

    % sh ./devrpm.sh
    (in the container)
    # sh gfarm/docker/dist/mkrpm.sh gfarm 2.8.0
    # rpm -Uvh rpmbuild/RPMS/x86_64/gfarm-gsi-*
    # sh gfarm/docker/dist/mkrpm.sh gfarm2fs 1.2.19
    # Ctrl-D

    % export PKG=gfarm
    % export VER=2.8.0
    % docker cp alma8:/root/rpmbuild/SRPMS/$PKG-$VER-1.src.rpm .
    % docker stop alma8
    % docker rm alma8

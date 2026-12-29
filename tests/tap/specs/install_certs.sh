#!/bin/sh
#
# Install the certificates mounted by "ssl off-with-certs" where Postgres and
# libpq expect them.
#
set -eu

src=/etc/pgaf/ssl
mkdir -p "$HOME/.postgresql"
cp $src/server/server.crt $src/server/server.key "$HOME/"
cp $src/client/postgresql.crt $src/client/postgresql.key "$HOME/.postgresql/"
cp $src/ca.crt "$HOME/.postgresql/root.crt"
chmod 0600 "$HOME/server.key" "$HOME/.postgresql/postgresql.key"

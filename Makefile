# Owner gate (`make gate`) is the oracle. /release B.7 runs it.
# `gate-linux` is one of its stages and can be run alone.

.PHONY: gate gate-linux

gate:
	/bin/bash ./scripts/with-postgres.sh /bin/bash ./scripts/gate.sh

gate-linux:
	./scripts/gate-linux.sh

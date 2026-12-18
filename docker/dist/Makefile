TERM_INHERIT = $${TERM+--env TERM='${TERM}'}

login:
	docker exec -u ${USER} $(TERM_INHERIT) \
		-w /home/${USER}/gfarm/docker/dist -it gfarm-c1 /bin/bash

down:
	sh ./dump-metadata.sh
	$(MAKE) -C jwt-server down
	docker compose down -t 2

down-v:
	$(MAKE) -C jwt-server down-v
	docker compose down -t 2
	docker volume rm -f gfarm-dist-data

BUILD_USER ?= $(shell id -un)
BUILD_UID ?= $(shell id -u)

.PHONY: bake-images
bake-images:
	cd ../.. && BUILD_USER=$(BUILD_USER) BUILD_UID=$(BUILD_UID) \
		docker buildx bake --load -f docker/dist/docker-bake.hcl gfarm
	$(MAKE) -C http-gateway bake-images

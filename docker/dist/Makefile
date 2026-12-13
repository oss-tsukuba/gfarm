TERM_INHERIT = $${TERM+--env TERM='${TERM}'}

# Keep shutdown responsive in the developer cluster.
COMPOSE_DOWN_TIMEOUT ?= 2
CONTAINER_USER ?= $(shell id -un)
COMPOSE_DOWN = docker compose down --timeout $(COMPOSE_DOWN_TIMEOUT) --remove-orphans

login:
	docker exec -u ${USER} $(TERM_INHERIT) \
		-w /home/${USER}/gfarm/docker/dist -it gfarm-c1 /bin/bash

.PHONY: dump-metadata down down-dist down-dist-v down-all down-all-v _remove-dist-volumes
dump-metadata:
	CONTAINER_USER=$(CONTAINER_USER) sh ./dump-metadata.sh

down:
	@echo "Use 'make down-dist' or 'make down-all' instead." >&2
	@exit 2

down-dist:
	CONTAINER_USER=$(CONTAINER_USER) sh ./dump-metadata.sh --leave-stopped
	$(COMPOSE_DOWN)
	$(MAKE) _remove-dist-volumes VOLUME_KIND=metadata

down-dist-v:
	CONTAINER_USER=$(CONTAINER_USER) sh ./clear-metadata-backup.sh
	$(COMPOSE_DOWN)
	$(MAKE) _remove-dist-volumes VOLUME_KIND=spool
	$(MAKE) _remove-dist-volumes VOLUME_KIND=metadata

# Retry network removal after JWT Server detaches from gfarm_net.
down-all:
	$(MAKE) down-dist
	$(MAKE) -C jwt-server down
	$(COMPOSE_DOWN)

down-all-v:
	$(MAKE) -C jwt-server down-v
	$(COMPOSE_DOWN) -v

_remove-dist-volumes:
	@case "$(VOLUME_KIND)" in spool|metadata) ;; *) echo "invalid VOLUME_KIND" >&2; exit 2;; esac
	@project=$$(sh ./compose-project.sh); \
	test -n "$$project"; \
	volumes=$$(docker volume ls -q \
		--filter "label=com.docker.compose.project=$$project" \
		--filter "label=org.gfarm.dist.$(VOLUME_KIND)=true"); \
	if [ -n "$$volumes" ]; then \
		printf '%s\n' "$$volumes" | xargs docker volume rm; \
	fi

BUILD_USER ?= $(shell id -un)
BUILD_UID ?= $(shell id -u)

.PHONY: bake-images
bake-images:
	cd ../.. && BUILD_USER=$(BUILD_USER) BUILD_UID=$(BUILD_UID) \
		docker buildx bake --load -f docker/dist/docker-bake.hcl gfarm
	$(MAKE) -C http-gateway bake-images

FROM docker.io/library/archlinux@sha256:97119fd9e21219b02b3c14ba256c9d3c0d031d07fc26c836c41ed793beeb5b74
ARG APP
ENV NATIVE_APP=${APP}
COPY packaging/native-apps /recipes
COPY tools/package_elf_deps.py /recipes/
RUN /recipes/build install-deps "$NATIVE_APP" && useradd --create-home --uid 20000 builder
USER builder
WORKDIR /home/builder
ARG DEFER_FETCH=0
RUN DEFER_FETCH="$DEFER_FETCH" /recipes/build prepare "$NATIVE_APP"
ENTRYPOINT ["/recipes/build","package"]

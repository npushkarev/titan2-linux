FROM ubuntu@sha256:19cad59657037cffa0ac9a48107019b768900ff1071140965827513ac866bd5e
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources \
    && apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends build-essential \
    && DEBIAN_FRONTEND=noninteractive apt-get build-dep -y --no-install-recommends qmltermwidget \
    && rm -rf /var/lib/apt/lists/*

FROM gcc:14-bookworm AS build
WORKDIR /src
COPY Makefile .
COPY include include
COPY server/es_server.c server/
RUN make build/euthersphere-server

FROM python:3.13-slim-bookworm
WORKDIR /app
COPY --from=build /src/build/euthersphere-server build/
COPY online/relay.py .
USER 10001:10001
EXPOSE 24443/tcp
ENTRYPOINT ["python", "-u", "relay.py", "serve", "--cert", "/tls/fullchain.pem", "--key", "/tls/privkey.pem"]

# Both stages are Debian bookworm, so the binary's glibc matches.
FROM gcc:12-bookworm AS build
WORKDIR /app
COPY Makefile ./
COPY include include
COPY src src
RUN make build/matchbook

FROM python:3.12-slim-bookworm
WORKDIR /app
COPY --from=build /app/build/matchbook build/matchbook
COPY web/server.py web/index.html web/
USER nobody
ENV PORT=8080 PYTHONUNBUFFERED=1
EXPOSE 8080
CMD ["python3", "web/server.py"]

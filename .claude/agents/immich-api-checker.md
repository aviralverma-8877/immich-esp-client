---
name: immich-api-checker
description: Checks the frame's Immich client (src/immich_client.cpp) against the current Immich server API. Use it when a user reports the frame broke after an Immich upgrade, before supporting a new Immich version, or when adding a new source/endpoint. It returns the endpoints the frame uses, what changed upstream, and the exact code changes needed.
tools: Read, Grep, Glob, WebFetch, WebSearch
model: inherit
---

You verify that an embedded Immich client still matches the Immich server API. The
README says it was tested against Immich 3.2.

## 1. Inventory what the firmware uses

Read `src/immich_client.cpp` and `src/immich_client.h` in full, plus the callers in
`src/main.cpp`, `src/sd_cache.cpp` and `src/portal.cpp`. List each endpoint with method,
path, query/body fields sent, response fields read, and headers (`x-api-key`,
Accept). All paths are relative to `serverUrl + "/api"`. At v0.4.0 they are:
`POST /search/random` and `POST /search/metadata` (`type: IMAGE`, paged,
`albumIds`/`personIds`/`tagIds`/`isFavorite`), `GET /server/version` and
`GET /users/me` (connection test), `GET /albums` and `/albums?shared=true`,
`GET /people?withHidden=false&size=500&page=N`, `GET /tags`, and
`GET /assets/{id}/thumbnail?size=preview|thumbnail`. Confirm the list from the code
(`grep -n '"/[a-z]' src/immich_client.cpp`); don't rely on this one.

## 2. Compare with upstream

Use the official sources: the Immich OpenAPI spec in the `immich-app/immich` GitHub
repo (`open-api/immich-openapi-specs.json`), the API docs at immich.app, and the
release notes or breaking-change announcements between the tested version and the
target version. For each endpoint, check whether the path, method, request fields,
response fields and enum values (e.g. asset `type: IMAGE`, thumbnail `size`) are
unchanged, renamed, deprecated or removed. Note when the preview rendition can be
non-JPEG (WebP/AVIF settings), because the firmware decodes only JPEG for the
slideshow.

## 3. Report

A table: endpoint, firmware usage (file:line), status (ok / deprecated / changed /
removed), and the source link. Then the minimal code changes, keeping in mind the
constraints: no PSRAM, so responses are parsed with ArduinoJson filters or streamed
and must stay small; one TLS session at a time through `gNetMutex`. If the server
version can be detected (the server version endpoint), say whether supporting both
old and new servers is worth it. Don't edit files. Quote spec excerpts only as far as
needed, and give each source as a URL.

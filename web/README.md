# RoDAQ Web

RoDAQ V1 local operator console built with **Vue 3**, **TypeScript**, and **Vite 8.3.x** (Node.js 26.x LTS for build/CI). Production builds emit immutable hashed assets and web_manifest.json under web/dist/, served same-origin by the rodaq Drogon HTTP server alongside /api/.

## Architecture & Boundaries

- Interactive visualization and control layer over the authoritative /api/ contract (server/api/openapi.yaml); never maintains a second Task state machine or predicts server state after HTTP 202.
- Explicit desktop browser target matrix: chrome111, edge111, firefox114, safari16.4.
- RoDAQ V1 is a single-user local application: the Web console opens directly without a login page, user account, Bearer token, cookie session, or API credential.
- The Server enforces loopback-only listening, exact Host validation, and exact validation of any supplied Origin; CORS is not enabled. This is a trusted local OS user/process model, not isolation between local processes.
- Data downloads use same-origin HEAD preflight followed by streamed GET; no Authorization header or credential is attached.
- Mutations remain memory-only and are never automatically replayed after a reload or uncertain outcome.

## Build & Verification

~~~bash
cd web
npm ci
npm run typecheck
npm run test:unit
npm run build
npm run test:e2e
~~~

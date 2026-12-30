# Changelog

## 0.3.4 — 2026-12-30

- Trust the system certificates by default on macOS, Linux and Windows. HTTPS requests previously failed verification unless `SSL_CERT_FILE` was set, because OpenSSL looked for them in a build directory.
- Use the prebuilt Aria 3.5.1 and Mira 1.7.0 packages when one matches the toolchain, and build the locked sources otherwise.
- Update OpenSSL to 4.1.1.

## 0.3.3 — 2026-12-17

- Send JSON and streaming completions through Mira 1.6.0 with the same timeout, cancellation and TLS verification policy. Do not retain a second copy of the SSE stream or emit events from HTTP error responses.
- Pin the refreshed Aria 3.5.0 release in the dependency lock and CI.

## 0.3.2 — 2026-12-17

- Use Aria 3.5.0's `Feature` for the shared lifecycle base, with a fallback to `ViewModel` for older SDKs.
- Align CI with the locked Aria revision and add direct links to setup and extension guides in both READMEs.

## 0.3.1 — 2026-12-15

- Preserve the last valid session and settings documents on write failures and report persistence errors to the user.
- Keep cancelled replies out of replacement sessions. Preserve tool results and failure status across reloads, and avoid blocking shutdown on approval prompts.
- Build against Aria 3.4.2 and Mira 1.5.0.

## 0.3.0 — 2026-11-30

- Adopt Aria's localization and application composition modules.
- Build the application and its tests against Aria 3.4.1, Mira 1.4.0 and OpenSSL 4.1.0 with ForgeRecipes 0.1.11.

## 0.2.0

- Select the published Aria 3.2.0 and Mira 1.1.1 dependencies.
- Move the Linux Qt CI route to GCC 14.
- Add one configure/build/test entry point with explicit platform selection.
- Validate typed CMake definitions, configuration, compilers, source/SDK locations
  and cached build identity before fetching or configuring.
- Apply selected macOS architectures and Visual Studio generator platforms to
  the actual application and test projects.

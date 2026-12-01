

<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
async def observe(bundle, out, seconds, interval, environment, udid, screenshot=False, keep_running=False):

<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
                async with Screenshot(dvt) as shot:
                    (out / "screen.png").write_bytes(await shot.get_screenshot())
            if not keep_running:
                # A game left rendering in the foreground drains a USB-powered device.
                async with ipad.ProcessControl(dvt) as pc:
                    await ipad._maybe(pc.kill(pid))


<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
    ap.add_argument("--screenshot", action="store_true", help="capture the final screen through DVT")
    ap.add_argument("--keep-running", action="store_true", help="leave the app running after the observation")


<!-- recovered: the original insertion point of the fragments below was not found in the rebuilt draft; appended in original time order -->
shots = [float(t) for t in a.shots.split(",") if t.strip()]
    asyncio.run(observe(a.bundle, a.out, a.seconds, a.interval, env, a.udid, a.screenshot, a.keep_running, shots))
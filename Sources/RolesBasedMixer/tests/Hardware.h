// Feed the production MCU parser and drain synchronously. The fixture never
// opens a MIDI client, binds a port, launches an app or starts a run loop.
static void surfacePacket(uint8_t status, uint8_t data1, uint8_t data2) {
    const uint8_t bytes[] = {status, data1, data2};
    mc_bytes(bytes, sizeof bytes);
    mc_drain();
}

// The lower line of a strip on the surface's display.
static BOOL surfaceShows(int strip, NSString *text) {
    NSString *label = [[NSString alloc] initWithBytes:gMCLcd + 56 + strip * 7 length:6 encoding:NSASCIIStringEncoding];
    return [[label stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet] isEqual:text];
}

static void surfaceTest(const char *name, BOOL (^body)(void)) {
    test(name, ^BOOL{
        project(YES);
        host.playheadTime = kCMTimeZero;
        host.undoManager.groupsByEvent = NO;
        gMCOffset = 0;
        gMCOn = gMCOnline = YES;
        @try {
            rr_poll();
            if (![gMCUid[0] isEqual:@"dialogue"] || ![gMCUid[8] isEqual:kMasterUID]) return FAILED;
            return body();
        } @finally {
            mc_drop(NO);
            gMCOut = 0;
            surfaceOutput = nil;
        }
    });
}

static void hardwareTests(void) {
    test("the surface defaults to Off and ignores a previously selected third-party MIDI device", ^BOOL{
        project(YES);
        if (mc_chosen() || gMCOn) return FAILED;
        prefs[kMCKey] = @"Other MIDI Device";
        surfacePacket(0x90, 0x5e, 127);
        return !mc_chosen() && !gMCOn && !host.playbackCalls && !host.isPlaying;
    });
    surfaceTest("the bridge gets Pan and Flip before motor positions and all Select lights after an edge bank tap", ^BOOL{
        gMCOut = gMCDst = 1;
        surfaceOutput = [NSMutableArray array];
        surfacePacket(0x90, 0x2e, 127); // Previous bank at the first strip.
        rr_poll();
        unsigned assignment = 0, selects = 0, travel = 0;
        BOOL flipOff = NO;
        for (NSData *packet in surfaceOutput) {
            if (packet.length != 3) continue;
            const uint8_t *m = packet.bytes;
            if (m[0] == 0x90 && m[1] >= 0x28 && m[1] <= 0x2d && m[2] == (m[1] == 0x2a ? 127 : 0))
                assignment |= 1 << (m[1] - 0x28);
            if (m[0] == 0x90 && m[1] == 0x32 && !m[2]) flipOff = YES;
            if (m[0] == 0x90 && m[1] >= 0x18 && m[1] <= 0x1f) selects |= 1 << (m[1] - 0x18);
            if (m[0] >= 0xe0 && m[0] <= 0xe7) {
                if (!flipOff || assignment != 0x3f) return FAILED;
                travel |= 1 << (m[0] - 0xe0);
            }
        }
        return selects == 0xff && travel == 0xff;
    });
    surfaceTest("unity is full scale and overload clears when the signal falls", ^BOOL{
        gMCOut = gMCDst = 1;
        surfaceOutput = [NSMutableArray array];
        mc_meterFeedback(2, 1);
        mc_meterFeedback(2, 1.1);
        mc_meterFeedback(2, 0);
        const uint8_t values[] = {0x2c, 0x2e, 0x2c, 0x2f, 0x20};
        if (surfaceOutput.count != sizeof values) return FAILED;
        for (int i = 0; i < sizeof values; ++i) {
            const uint8_t *m = surfaceOutput[i].bytes;
            if (surfaceOutput[i].length != 2 || m[0] != 0xd0 || m[1] != values[i]) return FAILED;
        }
        return YES;
    });
    surfaceTest("CommandPost Input Monitor does not arm automation", ^BOOL{
        const uint8_t bytes[] = {0x90, 0x46, 127, 0x00, 127, 0x00, 0, 0x46, 0};
        mc_bytes(bytes, sizeof bytes);
        mc_drain();
        return ![RBBusModel isArmedForRole:@"dialogue"] && !gMCShift;
    });
    surfaceTest("Play and Stop use native playback only when the playback state changes", ^BOOL{
        surfacePacket(0x90, 0x5e, 127);
        surfacePacket(0x80, 0x5e, 0);
        surfacePacket(0x90, 0x5e, 127);
        if (!host.isPlaying || host.playbackCalls != 1) return FAILED;
        surfacePacket(0x90, 0x5d, 127);
        surfacePacket(0x90, 0x5d, 0);
        surfacePacket(0x90, 0x5d, 127);
        return !host.isPlaying && host.playbackCalls == 2;
    });
    surfaceTest("fader touch, moves and release make one undo step and ignore motor feedback", ^BOOL{
        surfacePacket(0x90, 0x68, 127); // Touch fader one.
        if (gEditDepth || host.undoManager.canUndo) return FAILED;
        surfacePacket(0xe0, 0, 64);
        if (dialogue().gain >= 0.5 || host.undoManager.canUndo) return FAILED;
        surfacePacket(0xe0, 6, 109); // 14-bit position 13958, unity on the mixer scale.
        surfacePacket(0x80, 0x68, 0);
        surfacePacket(0xe0, 0, 0); // Motor echo after release.
        if (dialogue().gain != 1 || gEditDepth || !host.undoManager.canUndo) return FAILED;
        surfacePacket(0x90, 0x51, 127);
        return intact(0.5) && !host.undoManager.canUndo && host.undoManager.canRedo;
    });
    surfaceTest("a touch without a move leaves hidden mixes hidden", ^BOOL{
        if (![doHideUser() hasPrefix:@"hidden"]) return FAILED;
        rr_poll();
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0x80, 0x68, 0);
        return !countMixes() && !gEditDepth && !host.anchorCalls;
    });
    surfaceTest("moving a fader reveals the mixes and edits the restored live clip", ^BOOL{
        if (![doHideUser() hasPrefix:@"hidden"]) return FAILED;
        rr_poll();
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x80, 0x68, 0);
        FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
        return clip.localAudioEffects.gain == 1 && host.anchorCalls && !gEditDepth;
    });
    surfaceTest("overlapping role and master faders commit as a single undo step", ^BOOL{
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x90, 0x70, 127);
        surfacePacket(0xe8, 6, 109);
        surfacePacket(0x80, 0x68, 0);
        if (!gEditDepth || host.undoManager.canUndo) return FAILED;
        surfacePacket(0x80, 0x70, 0);
        if (dialogue().gain != 1 || stackVolume(rbm_stack(rbm_root(), kMasterUID, NO, NULL)) != 1 ||
            gEditDepth || !host.undoManager.canUndo) return FAILED;
        [host.undoManager undo];
        return intact(0.5) && !host.undoManager.canUndo;
    });
    surfaceTest("banking under a held fader blocks further moves until the next touch", ^BOOL{
        FixtureRoot *root = host.primaryObject;
        for (int i = 0; i < 8; ++i) {
            NSString *name = [NSString stringWithFormat:@"Track %d", i];
            FixtureRole *track = role(name, name, nil);
            FFAnchoredClip *mix = makeClip([kMixPrefix stringByAppendingString:name], nil, 0.75);
            mix.roles = [NSSet setWithObject:track];
            root.roles = [root.roles setByAddingObject:track];
            [root.anchoredItems addObject:mix];
        }
        ++gRBGen;
        // Layout is refreshed less frequently than meters during playback.
        for (int i = 0; i < 10 && gMCCount <= 8; ++i) rr_poll();
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x90, 0x2f, 127); // Next bank of eight strips.
        rr_poll();
        FFAnchoredClip *target = rbm_clipFor(root, gMCUid[0]);
        if (gMCOffset != 8 || dialogue().gain != 1 || target.localAudioEffects.gain != 0.75) return FAILED;
        surfacePacket(0xe0, 0, 64);
        surfacePacket(0x80, 0x68, 0);
        if (target.localAudioEffects.gain != 0.75) return FAILED;
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x80, 0x68, 0);
        if (target.localAudioEffects.gain != 1 || gEditDepth) return FAILED;
        mc_select(@"dialogue"); // Clicking a name plate outside this bank follows the strip.
        rr_poll();
        return !gMCOffset && [gMCUid[0] isEqual:@"dialogue"] && gMCLed[0x18] == 127;
    });
    surfaceTest("relative pan turns share an undo step until the knob goes idle", ^BOOL{
        dialogue().surroundPannerEffect = [FixtureStack new];
        surfacePacket(0xb0, 0x10, 3);
        surfacePacket(0xb0, 0x10, 0x41);
        if (dialogue().surroundPannerEffect.gain != 4 || !gEditDepth) return FAILED;
        gRRMoves[@"dialogue"][@"t"] = @0;
        rr_checkMoves();
        if (gEditDepth || !host.undoManager.canUndo) return FAILED;
        [host.undoManager undo];
        return !host.undoManager.canUndo && dialogue().surroundPannerEffect.gain == 0;
    });
    surfaceTest("mute, solo and arm apply to the mapped role and ignore note releases", ^BOOL{
        FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
        surfacePacket(0x90, 0x10, 127);
        surfacePacket(0x90, 0x10, 0);
        if (!clip || clip.isPlaybackEnabled) return FAILED;
        surfacePacket(0x90, 0x10, 127);
        surfacePacket(0x90, 0x08, 127);
        surfacePacket(0x90, 0x00, 127);
        if (!clip.isPlaybackEnabled || ![host.soloedObjects containsObject:clip] ||
            ![RBBusModel isArmedForRole:@"dialogue"]) return FAILED;
        surfacePacket(0x90, 0x08, 127);
        surfacePacket(0x90, 0x00, 127);
        return !host.soloedObjects.count && ![RBBusModel isArmedForRole:@"dialogue"] && intact(0.5);
    });
    surfaceTest("MIDI queued before a project switch cannot mute the newly mapped strip", ^BOOL{
        const uint8_t mute[] = {0x90, 0x10, 127};
        mc_bytes(mute, sizeof mute); // The main thread hasn't drained this packet yet.
        project(YES);
        host.playheadTime = kCMTimeZero;
        host.undoManager.groupsByEvent = NO;
        rr_poll();
        mc_drain();
        FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
        if (!clip.isPlaybackEnabled || host.undoManager.canUndo) return FAILED;
        surfacePacket(0x90, 0x10, 127); // A fresh press still works on the new mapping.
        return !clip.isPlaybackEnabled;
    });
    surfaceTest("MIDI queued while no project is open does nothing in the next one", ^BOOL{
        for (int partial = 0; partial < 2; ++partial) {
            host = nil; ++gRBGen; rr_poll();
            if (gRRKey || gMCUid[0]) return FAILED;
            const uint8_t mute[] = {0x90, 0x10, 127};
            mc_bytes(mute, partial ? 2 : 3);
            project(YES); host.playheadTime = kCMTimeZero; host.undoManager.groupsByEvent = NO;
            rr_poll();
            if (partial) mc_bytes(mute + 2, 1); // the rest of a press that began before
            mc_drain();
            FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
            if (!clip.isPlaybackEnabled) return FAILED;
            surfacePacket(0x90, 0x10, 127);
            if (clip.isPlaybackEnabled) return FAILED;
        }
        return YES;
    });
    surfaceTest("a handshake reply queued across a project switch still connects the surface", ^BOOL{
        const uint8_t confirmed[] = {0xf0, 0, 0, 0x66, 0x14, 0x03, 0xf7}, mute[] = {0x90, 0x10, 127};
        for (int split = 0; split < 2; ++split) {
            gMCOnline = NO;
            mc_bytes(mute, sizeof mute); mc_bytes(confirmed, split ? 4 : sizeof confirmed);
            project(YES); host.playheadTime = kCMTimeZero;
            rr_poll();
            if (split) mc_bytes(confirmed + 4, sizeof confirmed - 4);
            mc_drain();
            if (!gMCOnline || !clipOn(rbm_clipFor(rbm_root(), @"dialogue"))) return FAILED;
        }
        // A closed connection takes its handshake with it.
        gMCOnline = NO; mc_bytes(confirmed, sizeof confirmed); mc_discardInput(YES); mc_drain();
        return !gMCOnline;
    });
    surfaceTest("a touch release arriving at a full queue still frees the fader", ^BOOL{
        for (int positions = 0; positions < 2; ++positions) {
            surfacePacket(0x90, 0x68, 127);
            if (!gMC[0].touch) return FAILED;
            // Final Cut is busy: unmapped strips, or buttons without a function, fill the queue.
            for (int i = 0; i < 2100; ++i) {
                const uint8_t moved[] = {i % 2 ? 0xe5 : 0xb0, i % 2 ? i & 0x7f : 0x16, 1}, button[] = {0x90, 0x60, 127};
                mc_bytes(positions ? moved : button, 3);
            }
            const uint8_t release[] = {0x80, 0x68, 0}, press[] = {0x90, 0x10, 127};
            NSArray *before = [gMCQ copy];
            mc_bytes(press, sizeof press); if (before.count != 2000 || ![gMCQ isEqual:before]) return FAILED;
            mc_bytes(release, sizeof release);
            NSArray *want = [positions ? [before subarrayWithRange:NSMakeRange(0, 1999)] : before
                arrayByAddingObject:[NSData dataWithBytes:release length:sizeof release]];
            if (![gMCQ isEqual:want]) return FAILED;
            mc_drain();
            if (gMC[0].touch || !clipOn(rbm_clipFor(rbm_root(), @"dialogue"))) return FAILED;
            gMCOut = gMCDst = 1; surfaceOutput = [NSMutableArray array];
            rr_poll();
            BOOL followed = NO;
            for (NSData *packet in surfaceOutput) if (*(const uint8_t *)packet.bytes == 0xe0) followed = YES;
            gMCOut = 0; surfaceOutput = nil;
            if (!followed) return FAILED;
        }
        return YES;
    });
    surfaceTest("a full queue without positions keeps the last touches of every strip and stays bounded", ^BOOL{
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x90, 0x69, 127); // the second fader is held, and stays so
        if (dialogue().gain != 1 || !gEditDepth || !gMC[1].touch) return FAILED;
        const uint8_t button[] = {0x90, 0x60, 127};
        for (int i = 0; i < 2000; ++i) mc_bytes(button, sizeof button);
        if (gMCQ.count != 2000) return FAILED;
        // Two touch sensors chatter while Final Cut is busy. One ends released, the other held.
        for (int i = 0; i < 1000; ++i) {
            const uint8_t fader[] = {i % 2 ? 0x80 : 0x90, 0x68, i % 2 ? 0 : 127};
            const uint8_t master[] = {i % 2 ? 0x90 : 0x80, 0x70, i % 2 ? 127 : 0};
            mc_bytes(fader, sizeof fader);
            mc_bytes(master, sizeof master);
            if (gMCQ.count > 2018) return FAILED;
        }
        NSMutableArray *kept = [NSMutableArray array];
        for (NSData *message in gMCQ) {
            const uint8_t *b = message.bytes;
            if (mc_touchStrip(message) >= 0) [kept addObject:@[@(b[1]), @(b[0] == 0x90)]];
        }
        if (![kept isEqual:@[@[@0x68, @YES], @[@0x70, @NO], @[@0x68, @NO], @[@0x70, @YES]]]) return FAILED;
        mc_drain();
        if (gMC[0].touch || !gMC[1].touch || !gMC[8].touch || gEditDepth || gRRMoves.count ||
            dialogue().gain != 1 || !host.undoManager.canUndo) return FAILED;
        [host.undoManager undo];
        return dialogue().gain == 0.5 && !host.undoManager.canUndo;
    });
    surfaceTest("a repeated touch in a full button queue keeps the release before the new move", ^BOOL{
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x90, 0x69, 127);
        if (dialogue().gain != 1 || !gEditDepth || !gMC[1].touch) return FAILED;
        const uint8_t button[] = {0x90, 0x60, 127};
        for (int i = 0; i < 2000; ++i) mc_bytes(button, sizeof button);
        const uint8_t touches[] = {0x90, 0x68, 0, 0x90, 0x68, 127, 0x90, 0x68, 1};
        mc_bytes(touches, sizeof touches);
        if (gMCQ.count != 2002 || mc_touchOn(gMCQ[2000]) || !mc_touchOn(gMCQ[2001]) ||
            ![gMCQ.lastObject isEqual:[NSData dataWithBytes:touches + 6 length:3]]) return FAILED;
        mc_drain();
        if (gEditDepth || gRRMoves.count || !gMC[0].touch || !gMC[1].touch || !host.undoManager.canUndo) return FAILED;
        for (int i = 0; i < 2000; ++i) mc_bytes(button, sizeof button);
        const uint8_t releases[] = {0x80, 0x68, 64, 0x90, 0x68, 0};
        mc_bytes(releases, sizeof releases);
        if (gMCQ.count != 2001 || ![gMCQ.lastObject isEqual:[NSData dataWithBytes:releases + 3 length:3]]) return FAILED;
        mc_drain();
        if (gMC[0].touch || !gMC[1].touch) return FAILED;
        [host.undoManager undo];
        return dialogue().gain == 0.5 && !host.undoManager.canUndo;
    });
    surfaceTest("a duplicate touch at capacity stays before Undo and blocks motion until a fresh press", ^BOOL{
        const uint8_t button[] = {0x90, 0x60, 127};
        for (int i = 0; i < 1998; ++i) mc_bytes(button, sizeof button);
        const uint8_t controls[] = {0x90, 0x68, 127, 0x90, 0x51, 127, 0x90, 0x68, 1};
        mc_bytes(controls, sizeof controls);
        if (gMCQ.count != 2000 || ![gMCQ[1998] isEqual:[NSData dataWithBytes:controls + 6 length:3]]) return FAILED;
        mc_drain();
        surfacePacket(0xe0, 6, 109);
        if (!gMC[0].touch || !gMC[0].block || dialogue().gain != 0.5 || gEditDepth || host.undoManager.canUndo) return FAILED;
        surfacePacket(0x80, 0x68, 0);
        surfacePacket(0xe0, 6, 109);
        if (dialogue().gain != 0.5 || gEditDepth) return FAILED;
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        surfacePacket(0x80, 0x68, 0);
        return dialogue().gain == 1 && !gEditDepth && host.undoManager.canUndo;
    });
    surfaceTest("a mute nobody can read is shown as unknown, not as a dark lamp alone", ^BOOL{
        void (^poll)(void) = ^{ for (int i = 0; i < 12; ++i) rr_poll(); }; // the state is read at 2 Hz
        FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
        poll(); if (!surfaceShows(0, @"-6.0") || gMCLed[0x10]) return FAILED;
        clip.throwPlayback = YES; poll();
        if (!surfaceShows(0, @"Mute?") || !surfaceShows(1, @"Mute?")) return FAILED;
        clip.throwPlayback = NO; poll();
        if (!surfaceShows(0, @"-6.0")) return FAILED;
        gRRMutes = @{@"muted":[NSSet set], @"pending":[NSSet setWithObject:@"alice"]}; // one strip waits to be restored
        mc_refresh(gRROrder);
        if (!surfaceShows(0, @"-6.0") || !surfaceShows(1, @"Mute?")) return FAILED;
        gRRMutes = @{@"muted":[NSSet setWithObject:@"alice"], @"pending":[NSSet setWithObject:@"alice"]};
        mc_refresh(gRROrder);
        return surfaceShows(1, @"Mute?") && gMCLed[0x11] == 0x7f;
    });
    surfaceTest("a mute nobody can read stays on the display while automation moves the pan", ^BOOL{
        FFAnchoredClip *clip = rbm_clipFor(rbm_root(), @"dialogue");
        FixtureStack *pan = [FixtureStack new];
        dialogue().surroundPannerEffect = pan;
        // Every poll finds the pan somewhere else, so its readout never times out.
        __block double at = 0;
        void (^sweep)(void) = ^{ at = at < 80 ? at + 1 : 10; pan.gain = at; rr_poll(); };
        for (int i = 0; i < 12; ++i) sweep(); // the mutes are read at 2 Hz
        if (!surfaceShows(0, [NSString stringWithFormat:@"R%.0f", at])) return FAILED;
        clip.throwPlayback = YES;
        for (int i = 0; i < 12; ++i) sweep();
        for (int i = 0; i < 24; ++i) { sweep(); if (!surfaceShows(0, @"Mute?")) return FAILED; }
        clip.throwPlayback = NO;
        for (int i = 0; i < 12; ++i) sweep();
        if (!surfaceShows(0, [NSString stringWithFormat:@"R%.0f", at])) return FAILED;
        gRRMutes = @{@"muted":[NSSet set], @"pending":[NSSet setWithObject:@"dialogue"]}; // waits to be restored
        pan.gain = at + 5; mc_refresh(gRROrder);
        return surfaceShows(0, @"Mute?") ? YES : FAILED;
    });
    surfaceTest("a fader pulled to the bottom is kept when Final Cut stores its own lowest level", ^BOOL{
        dialogue().storedGain = ^(double v) { return MAX(v, rbm_lin(-96)); };
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 0, 0);
        surfacePacket(0x80, 0x68, 0);
        return dialogue().gain == rbm_lin(-96) && !gEditDepth && host.undoManager.canUndo && !dialogue().points.count;
    });
    surfaceTest("record arm does not follow the same role ID into another project", ^BOOL{
        surfacePacket(0x90, 0x00, 127);
        if (![RBBusModel isArmedForRole:@"dialogue"]) return FAILED;
        project(YES);
        host.playheadTime = kCMTimeZero;
        rr_poll();
        return [gMCUid[0] isEqual:@"dialogue"] && ![RBBusModel isArmedForRole:@"dialogue"];
    });
    surfaceTest("a hardware fader cannot join or end an on-screen mixer edit", ^BOOL{
        rbm_begin(@"Wheel");
        @try {
            if (![[RBBusModel setLevelDB:0 forRole:@"dialogue"] isEqual:@"edit pending"]) return FAILED;
            surfacePacket(0x90, 0x68, 127);
            surfacePacket(0xe0, 0, 64);
            surfacePacket(0x80, 0x68, 0);
            if (gEditDepth != 1 || gRRMoves.count || host.undoManager.canUndo || !intact(1)) return FAILED;
        } @finally {
            rbm_end();
        }
        if (!host.undoManager.canUndo || !intact(1)) return FAILED;
        [host.undoManager undo];
        return intact(0.5) && !host.undoManager.canUndo;
    });
    surfaceTest("switching projects during a fader move rolls back the old mix and protects the new one", ^BOOL{
        FixtureProject *previous = host;
        FixtureStack *edited = dialogue();
        surfacePacket(0x90, 0x68, 127);
        surfacePacket(0xe0, 6, 109);
        if (edited.gain != 1 || !gEditDepth) return FAILED;
        project(YES); // Same role IDs and project name in a different library.
        host.playheadTime = kCMTimeZero;
        surfacePacket(0x90, 0x10, 127); // A stale mute before the next layout refresh.
        if (!clipOn(rbm_clipFor(rbm_root(), @"dialogue"))) return FAILED;
        rr_poll();
        surfacePacket(0xe0, 0, 64);
        surfacePacket(0x80, 0x68, 0);
        return !gEditDepth && !gRRMoves.count && edited.gain == 0.5 && intact(0.5) &&
            !previous.undoManager.canUndo && !host.undoManager.canUndo;
    });
}

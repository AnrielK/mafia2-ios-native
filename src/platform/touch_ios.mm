// iOS touch controls for Mafia II, laid out like the Mafia (2002) port's (AnrielK/mafia-ios ios/host/ios_touch.m).
//
// Everything goes to the game as keyboard and mouse (input.cpp InjectKey / InjectMouseMove / InjectMouseButton), the
// way the Android port's default controls do: the camera is the game's mouse, so a drag turns it exactly as far as
// the finger moves, with no pad dead zone, acceleration or aim camera of the pad (the touch pad made the aiming
// camera jump). The handlers run on the game's thread: UIKit delivers touches while SDL pumps events (PumpSdl).
//
// What shows follows the game (GameStateBits: player, vehicle, movie), as in Mafia 1:
//   menu     the arrows, OK (Enter) and Back (Esc), the settings; a finger anywhere else is the mouse (SDL)
//   on foot  the left thumb walks (a floating stick: W A S D, sprint at the rim); the right side looks around (a drag
//            is the mouse); Aim (right mouse) big in the corner with Jump, Use, Cover and Reload around it, Fire
//            (left mouse) above the stick for the left thumb; Run, Fists, Car along the left; Pause, Map,
//            Camera at the top left, the weapon groups and previous / next weapon at the top right
//   in a car ◀ ▶ (A / D), Gas (W), Brake (S), Handbrake (Space), Exit (F); Horn, Limiter, Radio, Look back
//   a movie  only Skip
// Aiming: the gyroscope (CoreMotion) turns the camera too, while aiming (default), always, or never.
// Pause switches to the menu controls; "Hra" there resumes. The controls hide while a real controller is connected.
#import <UIKit/UIKit.h>
#import <CoreMotion/CoreMotion.h>
#import <GameController/GameController.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <atomic>
#include <cmath>

namespace native {
void Log(const char* fmt, ...);
void InjectKey(int sc, bool down);  // sc: an SDL scancode (USB HID usage)
void InjectMouseMove(int dx, int dy);
void InjectMouseButton(int button, bool down);
void InjectMouseWheel(int notches);
int GameStateBits();  // m2_script.cpp: 1 player, 2 vehicle, 4 movie, 8 known
extern std::atomic<uint64_t> g_frames;  // d3d9.cpp: presented frames
}

namespace {
enum : int { M_MENU = 1, M_FOOT = 2, M_CAR = 4, M_MOVIE = 8, M_MAP = 16 };
enum : int { SH_SMALL, SH_ROUND, SH_BIG, SH_PILL, SH_SQUARE };
// inputs besides SDL scancodes
enum : int { IN_LMB = 1000, IN_RMB, IN_MMB, IN_WHEEL_UP, IN_WHEEL_DOWN, IN_SETTINGS, IN_PAUSE, IN_RESUME, IN_SKIP, IN_TO_MENU, IN_VEHICLE,
             IN_WEAPONS, IN_MAP_OPEN, IN_MAP_CLOSE, IN_PAN_UP, IN_PAN_DOWN, IN_PAN_LEFT, IN_PAN_RIGHT };
}

@interface M2Control : NSObject
@property(nonatomic, copy) NSString* symbol;
@property(nonatomic, copy) NSString* text;
@property(nonatomic) int input, modes, shape;
@property(nonatomic) CGRect frame;
@property(nonatomic) BOOL visible, down, toggle;
@property(nonatomic) CFTimeInterval pressedAt;
@property(nonatomic) int generation;  // a press after a delayed release cancels that release
@property(nonatomic, strong) CALayer* layer;
@end
@implementation M2Control
@end

// The weapon ring's full-screen layer: it takes every touch while it is open.
@interface M2SwallowView : UIView
@property(nonatomic, copy) void (^onBegan)(CGPoint), (^onMoved)(CGPoint), (^onEnded)(CGPoint);
@end
@implementation M2SwallowView
- (void)touchesBegan:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e { if (_onBegan) _onBegan([t.anyObject locationInView:self]); }
- (void)touchesMoved:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e { if (_onMoved) _onMoved([t.anyObject locationInView:self]); }
- (void)touchesEnded:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e { if (_onEnded) _onEnded([t.anyObject locationInView:self]); }
- (void)touchesCancelled:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e {}
@end

static M2Control* Ctl(NSString* sym, NSString* text, int input, int modes, int shape) {
    M2Control* c = [M2Control new];
    c.symbol = sym;
    c.text = text;
    c.input = input;
    c.modes = modes;
    c.shape = shape;
    return c;
}

static void RegisterDefaults() {
    [NSUserDefaults.standardUserDefaults registerDefaults:@{@"m2_gyro" : @1, @"m2_gyro_sens" : @100, @"m2_touch_sens" : @100,
                                                            @"m2_gyro_invert" : @0, @"m2_show_fps" : @1}];
}

@interface M2TouchView : UIView
@end

@implementation M2TouchView {
    int _mode;  // M_* shown now, 0 hidden
    BOOL _manualMenu;  // the menu controls asked for (Pause, the cursor button) until the game controls are, or a scene change
    BOOL _menuSilent;  // the probe went quiet while the menu controls were asked for (the pause menu stops Lua)
    BOOL _pauseFresh;  // our Pause opened the pause menu and nothing was touched since: leaving it sends Esc again
    BOOL _lastPlayer, _inCar;
    CFTimeInterval _noPlayerSince;
    BOOL _resumeEsc;
    BOOL _hands;  // fists or a melee weapon in hand: Fire is Attack, Jump is Dodge, Aim the strong hit, no Reload
    NSArray<M2Control*>* _all;
    M2Control *_pause, *_map, *_cam, *_skip;
    M2Control *_fire, *_fire2, *_aim, *_jump, *_use, *_cover, *_reload, *_run, *_fists, *_enter, *_punch, *_crouch, *_walk, *_window;
    M2Control *_wprev, *_wnext, *_gPistol, *_gSmg, *_gRifle, *_gGrenade;
    M2Control *_left, *_right, *_gas, *_brake, *_hand, *_exit, *_horn, *_limit, *_radio, *_lookBack;
    M2Control* _vehicle;  // on foot / in a car by hand (the game's state is not read yet)
    M2Control *_mup, *_mdown, *_mleft, *_mright, *_ok, *_back, *_resume, *_gear, *_toMenu;
    NSMapTable<UITouch*, id>* _owner;  // touch -> M2Control, @"stick" or @"look"
    UITouch* _stickTouch;
    CGPoint _stickBase;
    BOOL _dir[4];  // W A S D held by the stick
    BOOL _rimRun;
    BOOL _walkOn;  // we toggled the game into walking (Caps Lock) for a light push of the stick
    CAShapeLayer *_base, *_knob;
    CGFloat _s;
    NSMapTable<UITouch*, NSValue*>* _lookLast;
    int _lookTouches;
    float _restX, _restY;  // mouse fractions
    // settings
    int _gyroMode;  // 0 off, 1 while aiming, 2 always
    float _gyroSens, _touchSens;
    BOOL _gyroInvert;
    CMMotionManager* _motion;
    NSTimeInterval _motionT;
    CADisplayLink* _link;
    NSTimer* _poll;
    int _aimHeld;
    M2Control *_wheel, *_mapClose, *_mapIn, *_mapOut, *_mapMark, *_pW, *_pA, *_pS, *_pD;
    BOOL _mapOpen;
    int _mapHolds;  // map drags under way (fingers, pan buttons): the left button is held while any is
    CGPoint _panDir;  // our Map button opened the game's map: only the map's controls until Close
    M2SwallowView* _ring;
    NSArray<CAShapeLayer*>* _ringSeg;
    CGPoint _ringC;
    NSInteger _ringSel;
    UITouch* _mapTap;  // map: a finger that may still be a tap (a click) rather than a drag of the arrow
    CGPoint _mapTapAt;
    CFTimeInterval _mapTapT;
    void (^_ringBlock)(NSInteger);
    UIImpactFeedbackGenerator* _haptic;
    UILabel* _fps;  // the frame rate, top centre (setting m2_show_fps)
    BOOL _showFps;
    uint64_t _fpsFrames;
    CFTimeInterval _fpsT;
}

- (instancetype)initWithFrame:(CGRect)f {
    if ((self = [super initWithFrame:f])) {
        self.multipleTouchEnabled = YES;
        self.backgroundColor = UIColor.clearColor;
        self.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        _owner = [NSMapTable strongToStrongObjectsMapTable];
        _lookLast = [NSMapTable strongToStrongObjectsMapTable];
        [self loadPrefs];
        const int F = M_FOOT, C = M_CAR, P = M_FOOT | M_CAR;
        _pause = Ctl(@"pause.fill", nil, IN_PAUSE, P, SH_SMALL);
        _map = Ctl(@"map", nil, IN_MAP_OPEN, P, SH_SMALL);
        _cam = Ctl(@"camera", nil, IN_MMB, C, SH_SMALL);  // middle mouse: the driving camera (on foot the stick does without it)
        _skip = Ctl(nil, @"Přeskočit", IN_SKIP, M_MOVIE, SH_PILL);
        // on foot, the right hand
        _fire = Ctl(nil, @"Střelba", IN_LMB, 0, SH_BIG);  // not shown: Fire is the left thumb's (above the stick)
        _aim = Ctl(@"scope", nil, IN_RMB, F, SH_BIG);
        _jump = Ctl(nil, @"Skok", SDL_SCANCODE_SPACE, F, SH_ROUND);
        _use = Ctl(nil, @"Akce", SDL_SCANCODE_E, F, SH_ROUND);
        _cover = Ctl(nil, @"Krytí", SDL_SCANCODE_LCTRL, F, SH_ROUND);
        _reload = Ctl(nil, @"Nabít", SDL_SCANCODE_R, F, SH_ROUND);
        _punch = Ctl(nil, @"Úder", SDL_SCANCODE_Q, 0, SH_SMALL);  // not shown: Fire hits, Jump dodges, Aim is the strong hit
        // on foot, the left hand
        _fire2 = Ctl(nil, @"Střelba", IN_LMB, F, SH_ROUND);
        _run = Ctl(@"figure.run", nil, SDL_SCANCODE_LSHIFT, 0, SH_SMALL);  // the stick runs and sprints
        _fists = Ctl(@"hand.raised", nil, SDL_SCANCODE_KP_4, 0, SH_SMALL);  // in the weapon ring now
        _enter = Ctl(@"car", nil, SDL_SCANCODE_F, F, SH_SMALL);
        _crouch = Ctl(@"figure.seated.side", nil, SDL_SCANCODE_C, F, SH_SMALL);  // the game's sneak / kneel (C)
        _walk = Ctl(@"figure.walk", nil, SDL_SCANCODE_CAPSLOCK, 0, SH_SMALL);  // the stick walks
        _window = Ctl(nil, @"Rozbít\nokno", SDL_SCANCODE_Q, F, SH_ROUND);  // break a window (Q)
        // on foot, the top right: weapons
        _wprev = Ctl(@"chevron.left", nil, IN_WHEEL_UP, 0, SH_SMALL);
        _wnext = Ctl(@"chevron.right", nil, IN_WHEEL_DOWN, 0, SH_SMALL);
        _gPistol = Ctl(nil, @"Pist.", SDL_SCANCODE_KP_6, 0, SH_SMALL);
        _gSmg = Ctl(nil, @"Sam.", SDL_SCANCODE_KP_8, 0, SH_SMALL);
        _gRifle = Ctl(nil, @"Puš.", SDL_SCANCODE_KP_2, 0, SH_SMALL);
        _gGrenade = Ctl(nil, @"Gran.", SDL_SCANCODE_1, 0, SH_SMALL);
        // in a car
        _left = Ctl(@"arrowtriangle.left.fill", nil, SDL_SCANCODE_A, C, SH_SQUARE);
        _right = Ctl(@"arrowtriangle.right.fill", nil, SDL_SCANCODE_D, C, SH_SQUARE);
        _gas = Ctl(nil, @"Plyn", SDL_SCANCODE_W, C, SH_SQUARE);
        _brake = Ctl(nil, @"Brzda", SDL_SCANCODE_S, C, SH_SQUARE);
        _hand = Ctl(nil, @"Ruční\nbrzda", SDL_SCANCODE_SPACE, C, SH_ROUND);
        _exit = Ctl(nil, @"Vystoupit", SDL_SCANCODE_F, C, SH_ROUND);
        _horn = Ctl(@"horn", nil, SDL_SCANCODE_E, C, SH_SMALL);
        _limit = Ctl(@"gauge.with.dots.needle.33percent", nil, SDL_SCANCODE_L, C, SH_SMALL);
        _radio = Ctl(@"radio", nil, SDL_SCANCODE_PERIOD, C, SH_SMALL);
        _lookBack = Ctl(@"eye", nil, SDL_SCANCODE_LSHIFT, C, SH_SMALL);
        // menus
        _mup = Ctl(@"arrowtriangle.up.fill", nil, SDL_SCANCODE_UP, M_MENU, SH_SQUARE);
        _mdown = Ctl(@"arrowtriangle.down.fill", nil, SDL_SCANCODE_DOWN, M_MENU, SH_SQUARE);
        _mleft = Ctl(@"arrowtriangle.left.fill", nil, SDL_SCANCODE_LEFT, M_MENU, SH_SQUARE);
        _mright = Ctl(@"arrowtriangle.right.fill", nil, SDL_SCANCODE_RIGHT, M_MENU, SH_SQUARE);
        _ok = Ctl(nil, @"OK", SDL_SCANCODE_RETURN, M_MENU, SH_PILL);
        _back = Ctl(nil, @"Zpět", SDL_SCANCODE_ESCAPE, M_MENU, SH_PILL);
        _resume = Ctl(@"gamecontroller", nil, IN_RESUME, M_MENU, SH_SMALL);  // back to the game controls
        _toMenu = Ctl(@"cursorarrow", nil, IN_TO_MENU, P, SH_SMALL);  // the menu controls, no key (a menu the game opened)
        _vehicle = Ctl(@"arrow.left.arrow.right", nil, IN_VEHICLE, F | C, SH_SMALL);  // on foot <-> car controls
        _gear = Ctl(@"gearshape", nil, IN_SETTINGS, M_MENU, SH_SMALL);
        _wheel = Ctl(@"circle.grid.cross.fill", nil, IN_WEAPONS, F, SH_SMALL);  // the weapon ring (as in Vietcong)
        // the map: pan (WASD), zoom (wheel), a marker (a click at the cursor; a finger dragged elsewhere moves it)
        _mapClose = Ctl(@"xmark", nil, IN_MAP_CLOSE, M_MAP, SH_SMALL);
        _mapIn = Ctl(@"plus.magnifyingglass", nil, IN_WHEEL_UP, M_MAP, SH_ROUND);
        _mapOut = Ctl(@"minus.magnifyingglass", nil, IN_WHEEL_DOWN, M_MAP, SH_ROUND);
        _mapMark = Ctl(nil, @"Značka", IN_RMB, M_MAP, SH_PILL);
        _pW = Ctl(@"arrowtriangle.up.fill", nil, IN_PAN_UP, 0, SH_SQUARE);
        _pS = Ctl(@"arrowtriangle.down.fill", nil, IN_PAN_DOWN, 0, SH_SQUARE);
        _pA = Ctl(@"arrowtriangle.left.fill", nil, IN_PAN_LEFT, 0, SH_SQUARE);
        _pD = Ctl(@"arrowtriangle.right.fill", nil, IN_PAN_RIGHT, 0, SH_SQUARE);
        _haptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
        _ringSel = -1;
        _all = @[ _pause, _map, _cam, _skip, _fire, _aim, _jump, _use, _cover, _reload, _punch, _fire2, _run, _fists, _enter, _crouch, _walk, _window,
                  _wprev, _wnext, _gPistol, _gSmg, _gRifle, _gGrenade, _left, _right, _gas, _brake, _hand, _exit, _horn,
                  _limit, _radio, _lookBack, _mup, _mdown, _mleft, _mright, _ok, _back, _resume, _gear, _toMenu, _vehicle,
                  _wheel, _mapClose, _mapIn, _mapOut, _mapMark, _pW, _pA, _pS, _pD ];
        for (M2Control* c in _all) {
            c.layer = [CALayer layer];
            c.layer.hidden = YES;
            [self.layer addSublayer:c.layer];
        }
        _base = [CAShapeLayer layer];
        _knob = [CAShapeLayer layer];
        for (CAShapeLayer* l in @[ _base, _knob ]) {
            l.fillColor = [UIColor colorWithWhite:1 alpha:l == _knob ? 0.3 : 0.1].CGColor;
            l.strokeColor = [UIColor colorWithWhite:1 alpha:0.35].CGColor;
            l.lineWidth = 1.5;
            l.hidden = YES;
            [self.layer addSublayer:l];
        }
        _fps = [UILabel new];
        _fps.font = [UIFont monospacedDigitSystemFontOfSize:13 weight:UIFontWeightSemibold];
        _fps.textColor = [UIColor colorWithWhite:1 alpha:0.9];
        _fps.backgroundColor = [UIColor colorWithWhite:0 alpha:0.35];
        _fps.textAlignment = NSTextAlignmentCenter;
        _fps.layer.cornerRadius = 6;
        _fps.layer.masksToBounds = YES;
        _fps.userInteractionEnabled = NO;
        _fps.hidden = !_showFps;
        [self addSubview:_fps];
        _poll = [NSTimer scheduledTimerWithTimeInterval:0.25 target:self selector:@selector(pollState) userInfo:nil repeats:YES];
        _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
        [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        [self setMode:M_MENU];
    }
    return self;
}

- (void)loadPrefs {
    RegisterDefaults();
    NSUserDefaults* ud = NSUserDefaults.standardUserDefaults;
    _gyroMode = (int)[ud integerForKey:@"m2_gyro"];
    _gyroSens = MAX(10, [ud integerForKey:@"m2_gyro_sens"]) / 100.f;
    _touchSens = MAX(10, [ud integerForKey:@"m2_touch_sens"]) / 100.f;
    _gyroInvert = [ud boolForKey:@"m2_gyro_invert"];
    _showFps = [ud boolForKey:@"m2_show_fps"];
    _fps.hidden = !_showFps;
}

// ---- the game's state ----
- (void)pollState {
    [self updateFps];
    if (GCController.controllers.count > 0) {  // a real controller: it is the game's pad, the touch controls go
        if (_mode) [self setMode:0];
        return;
    }
    // The state comes from a Lua probe that goes quiet for seconds now and then (a scene change, looking for the
    // state again): unknown keeps what shows, and "no player" has to last a second before the menu controls come
    // (the controls flipped to the menu ones in the middle of the game).
    const int s = native::GameStateBits();
    if ((s & 9) == 9) [self setHands:(s & 32) != 0];
    const BOOL known = (s & 8) != 0, player = known && (s & 1) != 0;
    const CFTimeInterval now = CACurrentMediaTime();
    if (s & 4) {  // a movie: whatever menu Pause opened is gone
        _manualMenu = NO;
        _pauseFresh = NO;
        _menuSilent = NO;
    }
    // The pause menu stops the game's Lua, so the probe goes silent while it is open: silence keeps the menu
    // controls (before, it threw them away and the game controls came back over the pause menu). The probe finding
    // the player again after that silence means the game runs on (resumed from the game's own menu).
    if (_manualMenu && !known) _menuSilent = YES;
    if (_manualMenu && _menuSilent && player) {
        _manualMenu = NO;
        _pauseFresh = NO;
        _menuSilent = NO;
    }
    // Back in the main menu the gameplay's Lua state is gone and the probe never answers again (no "no player"):
    // the main menu's background video says it, and it wins over a player bit left over from the mission.
    if (s & 16) {
        _lastPlayer = NO;
        _manualMenu = NO;
        _menuSilent = NO;
        _noPlayerSince = 0;
    } else if (known) {
        if (player) {
            if (!_lastPlayer) _manualMenu = NO;  // into a mission: the game controls
            _lastPlayer = YES;
            _inCar = (s & 2) != 0;
            _noPlayerSince = 0;
        } else if (_lastPlayer) {
            if (!_noPlayerSince) _noPlayerSince = now;
            if (now - _noPlayerSince > 1.0) _lastPlayer = NO;
        }
    }
    if ((s & 4) || !_lastPlayer || _manualMenu) _mapOpen = NO;
    int m = M_MENU;
    if (s & 4) m = M_MOVIE;
    else if (_lastPlayer && !_manualMenu) m = _mapOpen ? M_MAP : _inCar ? M_CAR : M_FOOT;
    [self setMode:m];
}

- (void)setHands:(BOOL)h {
    if (h == _hands) return;
    _hands = h;
    _fire2.text = h ? @"Útok" : @"Střelba";
    _jump.text = h ? @"Úhyb" : @"Skok";
    _aim.symbol = h ? nil : @"scope";
    _aim.text = h ? @"Silný\núder" : nil;
    _reload.modes = h ? 0 : M_FOOT;
    _reload.visible = (_reload.modes & _mode) != 0;
    _reload.layer.hidden = !_reload.visible;
    for (M2Control* c in @[ _fire2, _jump, _aim ]) [self draw:c];
}

- (void)setMode:(int)m {
    if (m == _mode) return;
    [self releaseAll];
    _mode = m;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (M2Control* c in _all) {
        c.visible = (c.modes & m) != 0;  // (the game's state is not read: "back to the game" always shows)
        c.layer.hidden = !c.visible;
    }
    _base.hidden = _knob.hidden = m != M_FOOT;
    [CATransaction commit];
    if (m == M_FOOT) [self drawStickAt:[self stickRest] d:CGPointZero idle:YES];
    native::Log("touch controls: %s (state bits %d)", m == M_FOOT ? "on foot" : m == M_CAR ? "car" : m == M_MOVIE ? "movie" : m == M_MENU ? "menu" : m == M_MAP ? "map" : "hidden", native::GameStateBits());
}

// menus and movies: only the controls take touches, the rest goes on to SDL (the game's mouse)
- (UIView*)hitTest:(CGPoint)p withEvent:(UIEvent*)e {
    if (self.hidden || !_mode) return nil;
    if (_mode == M_MENU || _mode == M_MOVIE) {
        if ([self controlAt:p]) return self;
        if (e.type == UIEventTypeTouches) _pauseFresh = NO;  // a tap in the game's menu
        return nil;
    }
    return self;
}

// The frame rate over the last half second (presented frames, d3d9.cpp).
- (void)updateFps {
    if (!_showFps) return;
    const CFTimeInterval now = CACurrentMediaTime();
    const uint64_t frames = native::g_frames.load(std::memory_order_relaxed);
    if (_fpsT == 0) {
        _fpsT = now;
        _fpsFrames = frames;
        return;
    }
    if (now - _fpsT < 0.5) return;
    const double fps = double(frames - _fpsFrames) / (now - _fpsT);
    _fpsT = now;
    _fpsFrames = frames;
    _fps.text = [NSString stringWithFormat:@"%.0f fps", fps];
    _fps.textColor = fps >= 50 ? [UIColor colorWithRed:0.6 green:1 blue:0.6 alpha:0.95]
                   : fps >= 30 ? [UIColor colorWithRed:1 green:0.9 blue:0.5 alpha:0.95]
                               : [UIColor colorWithRed:1 green:0.55 blue:0.5 alpha:0.95];
}

// ---- layout (Mafia 1's) ----
- (CGPoint)stickRest { return CGPointMake(_s * 110 + self.safeAreaInsets.left, self.bounds.size.height - _s * 100); }
- (CGFloat)stickRadius { return 64 * _s; }

- (void)layoutSubviews {
    [super layoutSubviews];
    const CGRect b = self.bounds;
    const UIEdgeInsets in = self.safeAreaInsets;
    const CGFloat W = b.size.width, H = b.size.height, s = MAX(0.8, MIN(1.5, H / 396.0));
    _s = s;
    const CGFloat x0 = MAX(in.left, 16) + 6 * s, xR = W - MAX(in.right, 16) - 6 * s;
    const CGFloat yB = H - MAX(in.bottom, 6) - 14 * s, yT = MAX(in.top, 4) + 10 * s;
    const CGFloat d = 44 * s, step = 52 * s, sd = 40 * s, gap = 8 * s;
    // the top left: pause, map, camera
    _pause.frame = CGRectMake(x0, yT, d, d);
    _map.frame = CGRectMake(x0 + step, yT, d, d);
    _cam.frame = CGRectMake(x0 + 2 * step, yT, d, d);
    _toMenu.frame = CGRectMake(x0 + 3 * step, yT, d, d);
    _vehicle.frame = CGRectMake(x0 + 4 * step, yT, d, d);
    // on foot, the right hand: Fire big in the corner, Aim / Jump / Use / Cover / Reload around it
    const CGFloat fd = 76 * s, rd = 52 * s;
    _fire.frame = CGRectMake(xR - fd, yB - fd, fd, fd);
    const CGPoint fc = CGPointMake(CGRectGetMidX(_fire.frame), CGRectGetMidY(_fire.frame));
    auto around = [&](CGFloat deg, CGFloat dist) {  // 0 = left, 90 = up
        const CGFloat a = deg * M_PI / 180;
        return CGRectMake(fc.x - cos(a) * dist - rd / 2, fc.y - sin(a) * dist - rd / 2, rd, rd);
    };
    // the corner is Aim (the right thumb aims and drags from it); Fire is above the walking stick. The rest goes up
    // from the corner in two columns: the game's minimap sits in the bottom right of the picture, just left of Aim.
    _aim.frame = CGRectOffset(_fire.frame, MIN(14 * s, W - CGRectGetMaxX(_fire.frame) - 4), 0);  // a little right of the minimap
    (void)around;
    const CGFloat colA = fc.x, colB = fc.x - rd - 12 * s, step2 = rd + 8 * s;
    auto at = [&](CGFloat cx, CGFloat cy) { return CGRectMake(cx - rd / 2, cy - rd / 2, rd, rd); };
    const CGFloat y1 = fc.y - fd / 2 - 8 * s - rd / 2;  // just above Aim
    _jump.frame = at(colA, y1);
    _use.frame = at(colA, y1 - step2);
    _reload.frame = at(colB, y1 - step2 / 2 - 6 * s);
    _cover.frame = at(colB - step2, y1);  // Cover beside Dodge, Break window beside Action
    _window.frame = at(colB - step2, y1 - step2);
    _punch.frame = CGRectMake(colA - sd / 2, CGRectGetMinY(_use.frame) - gap - sd, sd, sd);
    // the top right: previous / next weapon and the weapon groups
    _wnext.frame = CGRectMake(xR - sd, yT, sd, sd);
    _wprev.frame = CGRectMake(xR - 2 * sd - gap, yT, sd, sd);
    _gGrenade.frame = CGRectMake(xR - 3 * sd - 3 * gap, yT, sd, sd);
    _gRifle.frame = CGRectMake(xR - 4 * sd - 4 * gap, yT, sd, sd);
    _gSmg.frame = CGRectMake(xR - 5 * sd - 5 * gap, yT, sd, sd);
    _gPistol.frame = CGRectMake(xR - 6 * sd - 6 * gap, yT, sd, sd);
    _fps.frame = CGRectMake(W / 2 - 34 * s, yT, 68 * s, 20 * s);
    // on foot, the left hand: Run, Fists, Car above the stick, a second Fire above and right of it
    const CGPoint r = [self stickRest];
    _run.frame = CGRectMake(x0, r.y - [self stickRadius] - 14 * s - sd, sd, sd);
    _fists.frame = CGRectMake(x0, CGRectGetMinY(_run.frame) - gap - sd, sd, sd);
    _enter.frame = CGRectMake(x0, CGRectGetMinY(_run.frame) - gap - sd, sd, sd);  // Fists went into the weapon ring
    _crouch.frame = _run.frame;  // Sneak took the place of Run
    _walk.frame = CGRectOffset(_run.frame, sd + gap, 0);
    {
        const CGFloat f2 = 64 * s;
        _fire2.frame = CGRectMake(r.x + 64 * s + 18 * s - f2 / 2, r.y - 64 * s - 22 * s - f2 / 2, f2, f2);
    }
    // in a car: the left thumb steers, the right one drives
    const CGFloat bw = 74 * s, bh = 95 * s, gw = 78 * s, gh = 135 * s, hd = 52 * s;
    _left.frame = CGRectMake(x0, yB - bh, bw, bh);
    _right.frame = CGRectMake(x0 + bw + gap, yB - bh, bw, bh);
    _gas.frame = CGRectMake(xR - gw, yB - gh, gw, gh);
    _brake.frame = CGRectMake(xR - gw - gap - bw, yB - bh, bw, bh);
    {
        // The game's minimap: bottom right of the 16:9 picture (centred with bars in a wider window, user32.cpp
        // PresentRect). Brake goes left of it instead of over it.
        const CGFloat fw = MIN(W, H * 16 / 9), right = (W + fw) / 2;
        const CGRect mm = CGRectMake(right - 0.19 * fw, H - 0.28 * H, 0.12 * fw, 0.22 * H);
        if (CGRectIntersectsRect(_brake.frame, mm))
            _brake.frame = CGRectMake(CGRectGetMinX(mm) - gap - bw, yB - bh, bw, bh);
    }
    _hand.frame = CGRectMake(CGRectGetMidX(_brake.frame) - hd / 2, yB - bh - 10 * s - hd, hd, hd);
    _exit.frame = CGRectMake(CGRectGetMidX(_gas.frame) - hd / 2, yB - gh - 10 * s - hd, hd, hd);
    _horn.frame = CGRectMake(xR - sd, yT, sd, sd);
    _limit.frame = CGRectMake(xR - 2 * sd - gap, yT, sd, sd);
    _radio.frame = CGRectMake(xR - 3 * sd - 2 * gap, yT, sd, sd);
    _lookBack.frame = CGRectMake(x0, yB - bh - 12 * s - sd, sd, sd);
    // menus
    const CGFloat q = 42 * s, cx = x0 + q * 1.5 + 6 * s, cy = yB - q * 1.5 - 6 * s;
    _mup.frame = CGRectMake(cx - q / 2, cy - q * 1.5 - 4 * s, q, q);
    _mdown.frame = CGRectMake(cx - q / 2, cy + q * 0.5 + 4 * s, q, q);
    _mleft.frame = CGRectMake(cx - q * 1.5 - 4 * s, cy - q / 2, q, q);
    _mright.frame = CGRectMake(cx + q * 0.5 + 4 * s, cy - q / 2, q, q);
    _gear.frame = CGRectMake(x0, yT, d, d);
    _resume.frame = CGRectMake(x0 + step, yT, d, d);
    const CGFloat pw = 104 * s, ph = 42 * s;
    _ok.frame = CGRectMake(xR - pw, yB - ph, pw, ph);
    _back.frame = CGRectMake(xR - pw, yB - ph - 12 * s - ph, pw, ph);
    _skip.frame = CGRectMake(xR - 130 * s, yB - 46 * s, 130 * s, 46 * s);
    // the weapon ring button: top right; the map's controls: pan bottom left, zoom and marker bottom right
    _wheel.frame = CGRectMake(xR - d, yT, d, d);
    _mapClose.frame = CGRectMake(x0, yT, d, d);
    _pW.frame = _mup.frame;
    _pS.frame = _mdown.frame;
    _pA.frame = _mleft.frame;
    _pD.frame = _mright.frame;
    const CGFloat zd = 52 * s;
    _mapOut.frame = CGRectMake(xR - zd, yB - zd, zd, zd);
    _mapIn.frame = CGRectMake(xR - zd, yB - 2 * zd - gap, zd, zd);
    _mapMark.frame = CGRectMake(xR - zd - gap - pw, yB - ph, pw, ph);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (M2Control* c in _all) [self draw:c];
    [CATransaction commit];
    if (!_stickTouch && _mode == M_FOOT) [self drawStickAt:[self stickRest] d:CGPointZero idle:YES];
}

- (void)draw:(M2Control*)c {
    CALayer* l = c.layer;
    const CGRect f = c.frame;
    l.frame = f;
    l.cornerRadius = (c.shape == SH_SMALL || c.shape == SH_ROUND || c.shape == SH_BIG) ? f.size.width / 2
                     : c.shape == SH_PILL ? f.size.height / 2 : 14 * _s;
    l.backgroundColor = [UIColor colorWithWhite:c.down ? 1 : 0 alpha:c.down ? 0.35 : 0.28].CGColor;
    l.borderColor = [UIColor colorWithWhite:1 alpha:0.18].CGColor;
    l.borderWidth = 1;
    l.sublayers = nil;
    if (c.symbol) {
        const CGFloat pt = (c.shape == SH_SQUARE ? 19 : 15) * _s;
        UIImageSymbolConfiguration* cfg = [UIImageSymbolConfiguration configurationWithPointSize:pt weight:UIImageSymbolWeightRegular];
        UIImage* img = [[UIImage systemImageNamed:c.symbol withConfiguration:cfg] imageWithTintColor:[UIColor colorWithWhite:1 alpha:0.8]
                                                                                        renderingMode:UIImageRenderingModeAlwaysOriginal];
        if (img) {
            UIImage* flat = [[[UIGraphicsImageRenderer alloc] initWithSize:img.size] imageWithActions:^(UIGraphicsImageRendererContext*) {
                [img drawAtPoint:CGPointZero];
            }];
            CALayer* il = [CALayer layer];
            il.contents = (__bridge id)flat.CGImage;
            il.contentsScale = flat.scale;
            il.frame = CGRectMake((f.size.width - img.size.width) / 2, (f.size.height - img.size.height) / 2, img.size.width, img.size.height);
            [l addSublayer:il];
        }
    } else if (c.text) {
        CGFloat fs = (c.shape == SH_SQUARE || c.shape == SH_PILL ? 16 : f.size.width > 60 * _s ? 14 : 11) * _s;
        UIFont* font;
        for (;;) {  // smaller until the longest line fits inside the button
            font = [UIFont systemFontOfSize:fs weight:UIFontWeightMedium];
            UIFontDescriptor* it = [font.fontDescriptor fontDescriptorWithSymbolicTraits:UIFontDescriptorTraitItalic];
            if (it) font = [UIFont fontWithDescriptor:it size:fs];
            CGFloat widest = 0;
            for (NSString* line in [c.text componentsSeparatedByString:@"\n"])
                widest = MAX(widest, [line sizeWithAttributes:@{NSFontAttributeName : font}].width);
            const CGFloat room = c.shape == SH_PILL || c.shape == SH_SQUARE ? f.size.width - 8 * _s : f.size.width * 0.8;
            if (widest <= room || fs <= 7) break;
            fs -= 0.5;
        }
        NSMutableParagraphStyle* ps = [NSMutableParagraphStyle new];
        ps.alignment = NSTextAlignmentCenter;
        NSAttributedString* as = [[NSAttributedString alloc] initWithString:c.text attributes:@{
            NSFontAttributeName : font, NSForegroundColorAttributeName : [UIColor colorWithWhite:1 alpha:0.8], NSParagraphStyleAttributeName : ps}];
        const CGRect tb = [as boundingRectWithSize:CGSizeMake(f.size.width, CGFLOAT_MAX) options:NSStringDrawingUsesLineFragmentOrigin context:nil];
        CATextLayer* t = [CATextLayer layer];
        t.string = as;
        t.wrapped = YES;
        t.alignmentMode = kCAAlignmentCenter;
        t.contentsScale = UIScreen.mainScreen.scale;
        t.frame = CGRectMake(0, (f.size.height - ceil(tb.size.height)) / 2, f.size.width, ceil(tb.size.height) + 2);
        [l addSublayer:t];
    }
}

- (void)drawStickAt:(CGPoint)c d:(CGPoint)d idle:(BOOL)idle {
    const CGFloat r = [self stickRadius], k = 26 * _s;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _base.path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - r, c.y - r, 2 * r, 2 * r)].CGPath;
    _knob.path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x + d.x * r - k, c.y + d.y * r - k, 2 * k, 2 * k)].CGPath;
    _base.opacity = _knob.opacity = idle ? 0.6 : 1.0;
    [CATransaction commit];
}

// ---- input to the game ----
- (void)input:(M2Control*)c down:(BOOL)down {
    switch (c.input) {
        case IN_LMB: native::InjectMouseButton(SDL_BUTTON_LEFT, down); break;
        case IN_RMB:
            _aimHeld = MAX(0, _aimHeld + (down ? 1 : -1));
            native::InjectMouseButton(SDL_BUTTON_RIGHT, down);
            break;
        case IN_MMB: native::InjectMouseButton(SDL_BUTTON_MIDDLE, down); break;
        case IN_WHEEL_UP: if (down) native::InjectMouseWheel(1); break;
        case IN_WHEEL_DOWN: if (down) native::InjectMouseWheel(-1); break;
        case IN_SETTINGS: if (!down) [self showSettings]; break;
        case IN_WEAPONS: break;  // touchesBegan opens the ring
        // The game's map ignores the movement keys: it is dragged with the left button. A pan button drags it while
        // held (tick), like a finger on the map.
        case IN_PAN_UP: case IN_PAN_DOWN: case IN_PAN_LEFT: case IN_PAN_RIGHT: {
            const CGFloat k = down ? 1 : -1;
            if (c.input == IN_PAN_UP) _panDir.y += k;
            if (c.input == IN_PAN_DOWN) _panDir.y -= k;
            if (c.input == IN_PAN_LEFT) _panDir.x += k;
            if (c.input == IN_PAN_RIGHT) _panDir.x -= k;
            [self mapHold:down ? 1 : -1];
            break;
        }
        case IN_MAP_OPEN:  // M, and only the map's controls until Close
            native::InjectKey(SDL_SCANCODE_M, down);
            if (!down) {
                _mapOpen = YES;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_MAP_CLOSE:
            native::InjectKey(SDL_SCANCODE_M, down);
            if (!down) {
                _mapOpen = NO;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_PAUSE:  // Esc, and the menu controls for the pause menu
            native::InjectKey(SDL_SCANCODE_ESCAPE, down);
            if (!down) {
                _manualMenu = YES;
                _pauseFresh = YES;
                _menuSilent = NO;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_TO_MENU:  // a menu the game opened by itself: the menu controls, no key
            if (!down) {
                _manualMenu = YES;
                _pauseFresh = NO;
                _menuSilent = NO;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_RESUME:  // back to the game controls; Esc too when it closes the pause menu our Pause opened
            if (down) {
                _resumeEsc = _pauseFresh;
                if (_resumeEsc) native::InjectKey(SDL_SCANCODE_ESCAPE, true);
            } else {
                if (_resumeEsc) native::InjectKey(SDL_SCANCODE_ESCAPE, false);
                _manualMenu = NO;
                _lastPlayer = YES;  // until the game's state is read, the player says the game runs
                _pauseFresh = NO;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_VEHICLE:  // the car controls and back, by hand
            if (!down) {
                _inCar = !_inCar;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            break;
        case IN_SKIP:  // whatever the game skips a movie with: Esc, Enter, Space, a click
            native::InjectKey(SDL_SCANCODE_ESCAPE, down);
            native::InjectKey(SDL_SCANCODE_RETURN, down);
            native::InjectKey(SDL_SCANCODE_SPACE, down);
            native::InjectMouseButton(SDL_BUTTON_LEFT, down);
            native::Log("touch controls: skip %s", down ? "pressed" : "released");
            break;
        default:
            if (c.input > 0 && c.input < SDL_NUM_SCANCODES) native::InjectKey(SDL_Scancode(c.input), down);
            if (!down && (c == _enter || c == _exit)) {  // getting into / out of a car: its controls (no state yet)
                _inCar = c == _enter;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            }
            if (c == _back && !down && _pauseFresh && _manualMenu) {  // Back straight after Pause: the game goes on
                _manualMenu = NO;
                _pauseFresh = NO;
                dispatch_async(dispatch_get_main_queue(), ^{ [self pollState]; });
            } else if (_mode == M_MENU && down && c != _back) {
                _pauseFresh = NO;  // the arrows, OK: somewhere in the menu now
            }
            break;
    }
}

- (void)press:(M2Control*)c {
    if (c.down) return;
    c.down = YES;
    c.pressedAt = CACurrentMediaTime();
    c.generation++;
    c.layer.backgroundColor = [UIColor colorWithWhite:1 alpha:0.35].CGColor;
    [self input:c down:YES];
}
- (void)lift:(M2Control*)c {
    if (!c.down) return;
    c.down = NO;
    c.layer.backgroundColor = [UIColor colorWithWhite:0 alpha:0.28].CGColor;
    // The game polls the keyboard and mouse once a frame (DirectInput): a tap shorter than a few frames would be
    // pressed and released between two polls and never seen (Skip did nothing). Hold it at least 120 ms.
    const CFTimeInterval held = CACurrentMediaTime() - c.pressedAt;
    if (held < 0.12) {
        const int gen = c.generation;
        __weak M2TouchView* me = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t((0.12 - held) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (c.generation == gen && !c.down) [me input:c down:NO];
        });
        return;
    }
    [self input:c down:NO];
}

- (void)setDirs:(const BOOL*)want run:(BOOL)run {
    static const SDL_Scancode keys[4] = {SDL_SCANCODE_W, SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D};
    for (int i = 0; i < 4; ++i) {
        if (want[i] != _dir[i]) {
            _dir[i] = want[i];
            native::InjectKey(keys[i], want[i]);
        }
    }
    if (run != _rimRun) {
        _rimRun = run;
        native::InjectKey(SDL_SCANCODE_LSHIFT, run);
    }
}

// A light push walks: the game's walk / run toggle (Caps Lock) is tapped on and back off; letting go always runs again.
- (void)setWalk:(BOOL)walk {
    if (walk == _walkOn) return;
    _walkOn = walk;
    native::InjectKey(SDL_SCANCODE_CAPSLOCK, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        native::InjectKey(SDL_SCANCODE_CAPSLOCK, false);
    });
}

- (void)mapHold:(int)d {
    const int was = _mapHolds;
    _mapHolds = MAX(0, _mapHolds + d);
    if (!was && _mapHolds) native::InjectMouseButton(SDL_BUTTON_LEFT, true);
    if (was && !_mapHolds) native::InjectMouseButton(SDL_BUTTON_LEFT, false);
}

- (void)releaseAll {
    [self closeRing];
    for (M2Control* c in _all) [self lift:c];
    if (_mapHolds) [self mapHold:-_mapHolds];
    _panDir = CGPointZero;
    [_owner removeAllObjects];
    [_lookLast removeAllObjects];
    _stickTouch = nil;
    _lookTouches = 0;
    _aimHeld = 0;
    const BOOL none[4] = {NO, NO, NO, NO};
    [self setDirs:none run:NO];
    [self setWalk:NO];
}

- (M2Control*)controlAt:(CGPoint)p {
    M2Control* best = nil;
    CGFloat bd = 1e9;
    for (M2Control* c in _all) {
        if (!c.visible || !CGRectContainsPoint(CGRectInset(c.frame, -6 * _s, -6 * _s), p)) continue;
        const CGFloat dd = hypot(p.x - CGRectGetMidX(c.frame), p.y - CGRectGetMidY(c.frame));
        if (dd < bd) {
            bd = dd;
            best = c;
        }
    }
    return best;
}

// the camera: the game's mouse, whole counts, the fractions kept
- (void)look:(float)dx dy:(float)dy {
    _restX += dx;
    _restY += dy;
    const int ix = int(_restX), iy = int(_restY);
    _restX -= ix;
    _restY -= iy;
    if (ix || iy) native::InjectMouseMove(ix, iy);
}

- (void)moveStick:(CGPoint)p {
    CGFloat dx = p.x - _stickBase.x, dy = p.y - _stickBase.y;
    const CGFloat r = [self stickRadius], len = hypot(dx, dy);
    if (len > r) {
        dx *= r / len;
        dy *= r / len;
    }
    [self drawStickAt:_stickBase d:CGPointMake(dx / r, dy / r) idle:NO];
    const CGFloat dead = r * 0.3;
    const BOOL want[4] = {dy < -dead, dx < -dead, dy > dead, dx > dead};
    const BOOL moving = want[0] || want[1] || want[2] || want[3];
    // up to about two thirds out: walk; further: run; at the rim: sprint (each with a little hysteresis)
    [self setWalk:moving && !_inCar && len < r * (_walkOn ? 0.68 : 0.6)];
    [self setDirs:want run:len > r * (_rimRun ? 0.85 : 0.95)];
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)e {
    for (UITouch* t in touches) {
        const CGPoint p = [t locationInView:self];
        M2Control* c = [self controlAt:p];
        if (c && c.toggle) {
            if (c.down) [self lift:c];
            else [self press:c];
            continue;
        }
        if (c == _wheel) {  // a tap opens the ring; a finger dragged from the button picks on letting go
            [self openWeaponRing];
            [_owner setObject:@"ring" forKey:t];
            continue;
        }
        if (c) {
            [_owner setObject:c forKey:t];
            [self press:c];
            if (c == _fire || c == _fire2 || c == _aim) {  // a finger on Fire / Aim can drag to aim while it holds
                [_lookLast setObject:[NSValue valueWithCGPoint:p] forKey:t];
                _lookTouches++;
            }
            continue;
        }
        if (_mode == M_FOOT && p.x < self.bounds.size.width * 0.42 && !_stickTouch) {
            _stickTouch = t;
            _stickBase = p;
            [_owner setObject:@"stick" forKey:t];
            [self drawStickAt:p d:CGPointZero idle:NO];
        } else if (_mode == M_FOOT || _mode == M_CAR || _mode == M_MAP) {  // the rest looks around; the map: drags it
            [_owner setObject:_mode == M_MAP ? @"mapdrag" : @"look" forKey:t];
            if (_mode == M_MAP) {  // the map: the finger moves the game's mouse arrow; a short tap clicks
                _mapTap = t;
                _mapTapAt = p;
                _mapTapT = CACurrentMediaTime();
            }
            [_lookLast setObject:[NSValue valueWithCGPoint:p] forKey:t];
            _lookTouches++;
        }
    }
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)e {
    for (UITouch* t in touches) {
        const CGPoint p = [t locationInView:self];
        if (t == _stickTouch) {
            [self moveStick:p];
            continue;
        }
        if ([[_owner objectForKey:t] isEqual:@"ring"]) {
            if (_ring) [self ringHover:[t locationInView:_ring]];
            continue;
        }
        NSValue* last = [_lookLast objectForKey:t];
        if (!last) continue;
        const CGPoint q = last.CGPointValue;
        [_lookLast setObject:[NSValue valueWithCGPoint:p] forKey:t];
        // 4.5 mouse counts a point (the Android port's 1.5 a pixel at 3 pixels a point)
        const float g = 4.5f * _touchSens;
        [self look:float(p.x - q.x) * g dy:float(p.y - q.y) * g];
    }
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)e {
    for (UITouch* t in touches) {
        id o = [_owner objectForKey:t];
        if ([o isEqual:@"ring"]) {  // dragged onto a sector: that one; a plain tap leaves the ring open for a second tap
            if (_ringSel >= 0) [self ringPick:_ringSel];
            [_owner removeObjectForKey:t];
            continue;
        }
        if ([o isEqual:@"mapdrag"] && t == _mapTap) {
            const CGPoint p = [t locationInView:self];
            if (hypot(p.x - _mapTapAt.x, p.y - _mapTapAt.y) < 10 * _s && CACurrentMediaTime() - _mapTapT < 0.35) {
                native::InjectMouseButton(SDL_BUTTON_LEFT, true);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.1 * NSEC_PER_SEC)), dispatch_get_main_queue(),
                               ^{ native::InjectMouseButton(SDL_BUTTON_LEFT, false); });
            }
            _mapTap = nil;
        }
        if ([_lookLast objectForKey:t]) {
            [_lookLast removeObjectForKey:t];
            _lookTouches = MAX(0, _lookTouches - 1);
        }
        if ([o isKindOfClass:M2Control.class]) [self lift:(M2Control*)o];
        if (t == _stickTouch) {
            _stickTouch = nil;
            const BOOL none[4] = {NO, NO, NO, NO};
            [self setDirs:none run:NO];
            [self setWalk:NO];
            [self drawStickAt:[self stickRest] d:CGPointZero idle:YES];
        }
        [_owner removeObjectForKey:t];
    }
}
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)e { [self touchesEnded:touches withEvent:e]; }

// ---- the weapon ring (Vietcong's): the game's weapon groups (numpad, manual p. 10), the grenade, previous / next.
// Tap a sector, or drag from the button onto one and let go; the middle or beside the ring closes it. ----
- (void)tapKey:(SDL_Scancode)sc {
    native::InjectKey(sc, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.12 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ native::InjectKey(sc, false); });
}
- (void)openWeaponRing {
    __weak M2TouchView* me = self;
    [self openRingItems:@[ @[ @"Pistole", @"scope" ], @[ @"Samopal", @"flame.fill" ],
                           @[ @"Puška", @"target" ], @[ @"Granát", @"circle.circle.fill" ], @[ @"Schovat", @"eye.slash.fill" ],
                           @[ @"Pěsti", @"hand.raised.fill" ] ]
                   pick:^(NSInteger i) {
                       M2TouchView* v = me;
                       switch (i) {
                           // the PC version's weapon groups on the number keys (1 melee and throwables, 2 pistols,
                           // 3 submachine guns and shotguns, 4 rifles); the numpad (the console's D-pad) as well
                           case 0: [v tapKey:SDL_SCANCODE_2]; [v tapKey:SDL_SCANCODE_KP_6]; break;
                           case 1: [v tapKey:SDL_SCANCODE_3]; [v tapKey:SDL_SCANCODE_KP_8]; break;
                           case 2: {  // rifles share the long-gun group with the submachine guns: a second press
                                      // moves on to the next long gun
                               [v tapKey:SDL_SCANCODE_3]; [v tapKey:SDL_SCANCODE_KP_8];
                               dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
                                   [v tapKey:SDL_SCANCODE_3]; [v tapKey:SDL_SCANCODE_KP_8];
                               });
                               break;
                           }
                           case 3: {  // the game: "press twice to pick a grenade"
                               [v tapKey:SDL_SCANCODE_1];
                               dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(0.22 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ [v tapKey:SDL_SCANCODE_1]; });
                               break;
                           }
                           case 4: [v tapKey:SDL_SCANCODE_H]; break;  // Hide weapon
                           case 5: [v tapKey:SDL_SCANCODE_1]; [v tapKey:SDL_SCANCODE_KP_4]; break;
                       }
                   }];
}
- (void)openRingItems:(NSArray*)items pick:(void (^)(NSInteger))pick {
    [self closeRing];
    UIView* host = self.superview;
    if (!host) return;
    const CGFloat s = _s, R = 128 * s, r0 = 40 * s;
    M2SwallowView* v = [[M2SwallowView alloc] initWithFrame:host.bounds];
    v.backgroundColor = [UIColor colorWithWhite:0 alpha:0.30];
    v.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _ringC = CGPointMake(host.bounds.size.width / 2, host.bounds.size.height / 2);
    const NSUInteger n = items.count;
    NSMutableArray* segs = [NSMutableArray array];
    for (NSUInteger i = 0; i < n; i++) {
        const CGFloat a0 = -M_PI_2 + (i - 0.5) * 2 * M_PI / n + 0.03, a1 = -M_PI_2 + (i + 0.5) * 2 * M_PI / n - 0.03;
        UIBezierPath* pth = [UIBezierPath bezierPathWithArcCenter:_ringC radius:R startAngle:a0 endAngle:a1 clockwise:YES];
        [pth addArcWithCenter:_ringC radius:r0 + 6 * s startAngle:a1 endAngle:a0 clockwise:NO];
        [pth closePath];
        CAShapeLayer* sl = [CAShapeLayer layer];
        sl.path = pth.CGPath;
        sl.fillColor = [UIColor colorWithWhite:1 alpha:0.14].CGColor;
        sl.strokeColor = [UIColor colorWithWhite:1 alpha:0.28].CGColor;
        sl.lineWidth = 1;
        [v.layer addSublayer:sl];
        [segs addObject:sl];
        const CGFloat am = -M_PI_2 + i * 2 * M_PI / n, rm = (R + r0) / 2 + 4 * s;
        const CGPoint c = CGPointMake(_ringC.x + rm * cos(am), _ringC.y + rm * sin(am));
        UIImageView* iv = [[UIImageView alloc]
            initWithImage:[UIImage systemImageNamed:items[i][1]
                                  withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:22 * s weight:UIImageSymbolWeightMedium]]];
        iv.tintColor = UIColor.whiteColor;
        iv.center = CGPointMake(c.x, c.y - 9 * s);
        UILabel* l = [[UILabel alloc] initWithFrame:CGRectMake(c.x - 44 * s, c.y + 8 * s, 88 * s, 18 * s)];
        l.text = items[i][0];
        l.textColor = UIColor.whiteColor;
        l.textAlignment = NSTextAlignmentCenter;
        l.font = [UIFont systemFontOfSize:12 * s weight:UIFontWeightSemibold];
        l.adjustsFontSizeToFitWidth = YES;
        [v addSubview:iv];
        [v addSubview:l];
    }
    CAShapeLayer* mid = [CAShapeLayer layer];
    mid.path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(_ringC.x - r0, _ringC.y - r0, 2 * r0, 2 * r0)].CGPath;
    mid.fillColor = [UIColor colorWithWhite:0 alpha:0.35].CGColor;
    mid.strokeColor = [UIColor colorWithWhite:1 alpha:0.28].CGColor;
    [v.layer addSublayer:mid];
    UIImageView* x = [[UIImageView alloc]
        initWithImage:[UIImage systemImageNamed:@"xmark"
                              withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:16 * s weight:UIImageSymbolWeightSemibold]]];
    x.tintColor = [UIColor colorWithWhite:1 alpha:0.8];
    x.center = _ringC;
    [v addSubview:x];
    __weak M2TouchView* me = self;
    v.onBegan = ^(CGPoint p) { [me ringHover:p]; };
    v.onMoved = ^(CGPoint p) { [me ringHover:p]; };
    v.onEnded = ^(CGPoint p) {
        M2TouchView* t = me;
        [t ringHover:p];
        if (t->_ringSel >= 0) [t ringPick:t->_ringSel];
        else [t closeRing];
    };
    _ringSeg = segs;
    _ringSel = -1;
    _ringBlock = pick;
    [host addSubview:v];
    _ring = v;
    [_haptic impactOccurred];
}
- (void)ringHover:(CGPoint)p {
    if (!_ring) return;
    const CGFloat dx = p.x - _ringC.x, dy = p.y - _ringC.y, dist = hypot(dx, dy), s = _s;
    const NSInteger n = _ringSeg.count;
    NSInteger sel = -1;
    if (dist > 40 * s && dist < 128 * s * 1.6) {
        CGFloat a = atan2(dx, -dy);  // 0 at the top, clockwise
        if (a < 0) a += 2 * M_PI;
        sel = NSInteger(floor((a + M_PI / n) / (2 * M_PI / n))) % n;
    }
    if (sel == _ringSel) return;
    if (sel >= 0) [_haptic impactOccurred];
    _ringSel = sel;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (NSInteger i = 0; i < n; i++) _ringSeg[i].fillColor = [UIColor colorWithWhite:1 alpha:i == sel ? 0.42 : 0.14].CGColor;
    [CATransaction commit];
}
- (void)ringPick:(NSInteger)i {
    void (^blk)(NSInteger) = _ringBlock;
    [_haptic impactOccurred];
    [self closeRing];
    if (blk) blk(i);
}
- (void)closeRing {
    [_ring removeFromSuperview];
    _ring = nil;
    _ringSeg = nil;
    _ringSel = -1;
    _ringBlock = nil;
}

// ---- the gyroscope ----
- (void)tick:(CADisplayLink*)link {
    if (_mode == M_MAP && (_panDir.x || _panDir.y)) [self look:float(_panDir.x) * 14 * _s dy:float(_panDir.y) * 14 * _s];
    const BOOL want = _gyroMode && (_mode == M_FOOT || _mode == M_CAR) && CMMotionManager.class;
    if (want) {
        if (!_motion) _motion = [CMMotionManager new];
        if (_motion.deviceMotionAvailable && !_motion.deviceMotionActive) {
            _motion.deviceMotionUpdateInterval = 1.0 / 120;
            [_motion startDeviceMotionUpdatesUsingReferenceFrame:CMAttitudeReferenceFrameXArbitraryZVertical];
            _motionT = 0;
            native::Log("touch controls: gyro on");
        }
    } else if (_motion.deviceMotionActive) {
        [_motion stopDeviceMotionUpdates];
        native::Log("touch controls: gyro off");
    }
    CMDeviceMotion* dm = _motion.deviceMotionActive ? _motion.deviceMotion : nil;
    if (!dm) return;
    const NSTimeInterval t = dm.timestamp, dt = _motionT ? t - _motionT : 0;
    _motionT = t;
    const BOOL aiming = _aimHeld > 0 || _lookTouches > 0;
    if (dt <= 0 || dt >= 0.1 || !(_gyroMode == 2 || aiming)) return;
    const CMRotationRate w = dm.rotationRate;
    const CMAcceleration g = dm.gravity;
    const double gl = sqrt(g.x * g.x + g.y * g.y + g.z * g.z);
    // screen right in the device's frame (CoreMotion: x right and y up in portrait, z out of the screen)
    double h[3] = {0, 1, 0};
    const UIInterfaceOrientation o = self.window.windowScene.interfaceOrientation;
    if (o == UIInterfaceOrientationLandscapeRight) h[1] = -1;
    else if (o == UIInterfaceOrientationPortrait) h[0] = 1, h[1] = 0;
    else if (o == UIInterfaceOrientationPortraitUpsideDown) h[0] = -1, h[1] = 0;
    // yaw about the world's vertical (the same however the phone is held), pitch about the screen's width
    double yaw = gl > 0.1 ? (w.x * g.x + w.y * g.y + w.z * g.z) / gl : 0, pitch = w.x * h[0] + w.y * h[1] + w.z * h[2];
    const double r = hypot(yaw, pitch), soft = 0.04;  // rad/s: a steady hand's tremor fades out
    if (r < soft) {
        yaw *= r / soft;
        pitch *= r / soft;
    }
    const double k = 800.0 * _gyroSens * dt;  // mouse counts a radian, as the Android port's gyro
    [self look:float(yaw * k) dy:float(-pitch * k * (_gyroInvert ? -1 : 1))];
}

// ---- settings (the gear in the menus) ----
- (void)present:(UIAlertController*)a {
    UIViewController* vc = self.window.rootViewController;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    if (!vc) return;
    a.popoverPresentationController.sourceView = self;
    a.popoverPresentationController.sourceRect = _gear.frame;
    [vc presentViewController:a animated:YES completion:nil];
}
- (void)choose:(NSString*)title note:(NSString*)note key:(NSString*)key values:(NSArray*)values labels:(NSArray<NSString*>*)labels {
    NSUserDefaults* ud = NSUserDefaults.standardUserDefaults;
    id cur = [ud objectForKey:key];
    __weak M2TouchView* me = self;
    UIAlertController* a = [UIAlertController alertControllerWithTitle:title message:note preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSUInteger i = 0; i < values.count; i++) {
        id v = values[i];
        const BOOL on = cur && [[cur description] isEqualToString:[v description]];
        [a addAction:[UIAlertAction actionWithTitle:[labels[i] stringByAppendingString:on ? @"  ✓" : @""]
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction*) {
                                                [ud setObject:v forKey:key];
                                                [me loadPrefs];
                                                native::Log("touch controls: %s = %s", key.UTF8String, [v description].UTF8String);
                                            }]];
    }
    [a addAction:[UIAlertAction actionWithTitle:@"Zrušit" style:UIAlertActionStyleCancel handler:nil]];
    [self present:a];
}
static NSString* Label(long v, NSArray* values, NSArray<NSString*>* labels) {
    for (NSUInteger i = 0; i < values.count; i++)
        if ([values[i] longValue] == v) return [labels[i] componentsSeparatedByString:@" ("][0];
    return [NSString stringWithFormat:@"%ld %%", v];
}
- (void)showSettings {
    RegisterDefaults();
    NSUserDefaults* ud = NSUserDefaults.standardUserDefaults;
    __weak M2TouchView* me = self;
    NSArray *gv = @[ @0, @1, @2 ], *gl = @[ @"Vypnuto", @"Při míření (doporučeno)", @"Pořád" ];
    NSArray *yv = @[ @50, @100, @150, @250 ], *yl = @[ @"Nízká", @"Střední (doporučeno)", @"Vysoká", @"Velmi vysoká" ];
    NSArray *sv = @[ @50, @75, @100, @150, @200 ], *sl = @[ @"Velmi nízká", @"Nízká", @"Střední (doporučeno)", @"Vysoká", @"Velmi vysoká" ];
    UIAlertController* a = [UIAlertController alertControllerWithTitle:@"Ovládání"
                                                               message:@"Změny platí hned."
                                                        preferredStyle:UIAlertControllerStyleActionSheet];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Míření gyroskopem: %@", Label([ud integerForKey:@"m2_gyro"], gv, gl)]
                                          style:UIAlertActionStyleDefault
                                        handler:^(UIAlertAction*) {
                                            [me choose:@"Míření gyroskopem"
                                                  note:@"Natočením telefonu se míří jemněji než prstem. „Při míření“: když držíš Míření nebo Střelbu, nebo táhneš prstem po pravé straně."
                                                   key:@"m2_gyro" values:gv labels:gl];
                                        }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Citlivost gyroskopu: %@", Label([ud integerForKey:@"m2_gyro_sens"], yv, yl)]
                                          style:UIAlertActionStyleDefault
                                        handler:^(UIAlertAction*) {
                                            [me choose:@"Citlivost gyroskopu" note:@"Jak rychle se otáčí pohled, když natočíš telefon."
                                                   key:@"m2_gyro_sens" values:yv labels:yl];
                                        }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Obrácený gyroskop nahoru/dolů: %@", [ud boolForKey:@"m2_gyro_invert"] ? @"ano" : @"ne"]
                                          style:UIAlertActionStyleDefault
                                        handler:^(UIAlertAction*) {
                                            [me choose:@"Gyroskop nahoru/dolů" note:nil key:@"m2_gyro_invert" values:@[ @0, @1 ] labels:@[ @"Normálně", @"Obráceně" ]];
                                        }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Citlivost dotyku: %@", Label([ud integerForKey:@"m2_touch_sens"], sv, sl)]
                                          style:UIAlertActionStyleDefault
                                        handler:^(UIAlertAction*) {
                                            [me choose:@"Citlivost dotyku" note:@"Jak rychle se otáčí pohled tažením prstu."
                                                   key:@"m2_touch_sens" values:sv labels:sl];
                                        }]];
    [a addAction:[UIAlertAction actionWithTitle:[NSString stringWithFormat:@"Zobrazit FPS: %@", [ud boolForKey:@"m2_show_fps"] ? @"ano" : @"ne"]
                                          style:UIAlertActionStyleDefault
                                        handler:^(UIAlertAction*) {
                                            [me choose:@"Zobrazit FPS" note:@"Počet snímků za sekundu nahoře uprostřed." key:@"m2_show_fps"
                                                values:@[ @1, @0 ] labels:@[ @"Ano", @"Ne" ]];
                                        }]];
    [a addAction:[UIAlertAction actionWithTitle:@"Zrušit" style:UIAlertActionStyleCancel handler:nil]];
    [self present:a];
}
@end

void IosTouchControlsInstall(SDL_Window* window) {
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_UIKIT) {
        native::Log("touch controls: no UIKit window (%s)", SDL_GetError());
        return;
    }
    UIWindow* w = info.info.uikit.window;
    UIView* root = w.rootViewController.view ?: w;
    M2TouchView* v = [[M2TouchView alloc] initWithFrame:root.bounds];
    [root addSubview:v];
    native::Log("touch controls: installed over %.0fx%.0f", root.bounds.size.width, root.bounds.size.height);
}

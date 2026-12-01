#import "x2_launcher.h"
#include <stdlib.h>
#include <string.h>

/* One row of x2/launcher.json (see tools/shell_settings.py). */
@interface X2Setting : NSObject
@property(nonatomic, copy) NSString *env, *kind, *section, *label, *note, *def, *on, *off;
@property(nonatomic, copy) NSArray<NSArray<NSString *> *> *options;
@property(nonatomic) double min, max, step;
@property(nonatomic) BOOL fixed;   /* already in the environment: shown, not changed */
@end
@implementation X2Setting
- (BOOL)accepts:(NSString *)v
{
    if ([self.kind isEqualToString:@"toggle"]) return [v isEqualToString:self.on] || [v isEqualToString:self.off];
    if ([self.kind isEqualToString:@"choice"]) {
        for (NSArray<NSString *> *o in self.options) if ([o[0] isEqualToString:v]) return YES;
        return NO;
    }
    double n = v.doubleValue;
    return v.length && isfinite(n) && n >= self.min && n <= self.max;
}
- (BOOL)isDefault:(NSString *)v
{
    if ([self.kind isEqualToString:@"range"]) return fabs(v.doubleValue - self.def.doubleValue) < 1e-6;
    return [v isEqualToString:self.def];
}
@end

static NSString *saved_key(X2Setting *s) { return [@"x2.launcher." stringByAppendingString:s.env]; }

static NSArray<X2Setting *> *load_settings(void)
{
    NSString *path = [NSBundle.mainBundle pathForResource:@"launcher" ofType:@"json" inDirectory:@"x2"];
    NSData *data = path ? [NSData dataWithContentsOfFile:path] : nil;
    NSDictionary *root = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
    if (![root isKindOfClass:NSDictionary.class]) {
        fprintf(stderr, "x2 launcher: no settings list in the app (x2/launcher.json)\n");
        return @[];
    }
    NSMutableArray *list = [NSMutableArray array];
    for (NSDictionary *d in root[@"settings"]) {
        X2Setting *s = [X2Setting new];
        s.env = d[@"env"]; s.kind = d[@"kind"]; s.section = d[@"section"]; s.label = d[@"label"];
        s.note = d[@"note"]; s.def = d[@"default"]; s.on = d[@"on"]; s.off = d[@"off"]; s.options = d[@"options"];
        s.min = [d[@"min"] doubleValue]; s.max = [d[@"max"] doubleValue]; s.step = [d[@"step"] doubleValue];
        s.fixed = getenv(s.env.UTF8String) != NULL;
        [list addObject:s];
    }
    return list;
}

/* Current values: the environment's for a fixed setting, else the saved
 * choice (if the game still offers it), else the tested default. */
static NSMutableDictionary<NSString *, NSString *> *initial_values(NSArray<X2Setting *> *settings)
{
    const char *saved_env = getenv("X2_SAVED_CHOICES");
    BOOL use_saved = !(saved_env && !strcmp(saved_env, "0"));
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    for (X2Setting *s in settings) {
        if (s.fixed) { values[s.env] = @(getenv(s.env.UTF8String)); continue; }
        id saved = use_saved ? [NSUserDefaults.standardUserDefaults objectForKey:saved_key(s)] : nil;
        values[s.env] = [saved isKindOfClass:NSString.class] && [s accepts:saved] ? saved : s.def;
    }
    return values;
}

/* Into the environment before the game starts.  Only a choice that differs
 * from the tested default is stored, so a setting left at its default
 * follows the defaults of a later build. */
static void apply(NSArray<X2Setting *> *settings, NSDictionary<NSString *, NSString *> *values, BOOL save)
{
    NSUserDefaults *ud = NSUserDefaults.standardUserDefaults;
    for (X2Setting *s in settings) {
        if (s.fixed) continue;
        NSString *v = values[s.env];
        setenv(s.env.UTF8String, v.UTF8String, 1);
        if (save) {
            if ([s isDefault:v]) [ud removeObjectForKey:saved_key(s)];
            else [ud setObject:v forKey:saved_key(s)];
        }
        fprintf(stderr, "x2 launcher: %s=%s%s\n", s.env.UTF8String, v.UTF8String, [s isDefault:v] ? "" : " (chosen)");
    }
}

@interface X2LauncherController : UITableViewController
@property(nonatomic, copy) NSArray<X2Setting *> *settings;
@property(nonatomic, copy) NSArray<NSString *> *sections;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *values;
@property(nonatomic, copy) void (^start)(void);
@end

@implementation X2LauncherController
- (NSArray<X2Setting *> *)rowsIn:(NSInteger)section
{
    NSString *name = self.sections[section];
    NSMutableArray *rows = [NSMutableArray array];
    for (X2Setting *s in self.settings) if ([s.section isEqualToString:name]) [rows addObject:s];
    return rows;
}
- (void)viewDidLoad
{
    [super viewDidLoad];
    NSMutableArray *sections = [NSMutableArray array];
    for (X2Setting *s in self.settings) if (![sections containsObject:s.section]) [sections addObject:s.section];
    self.sections = sections;
    self.title = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: @"x2ios";
    self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Play"
        style:UIBarButtonItemStyleDone target:self action:@selector(play)];

    UIButton *play = [UIButton buttonWithType:UIButtonTypeSystem];
    UIButtonConfiguration *c = [UIButtonConfiguration filledButtonConfiguration];
    c.title = @"Play"; c.cornerStyle = UIButtonConfigurationCornerStyleLarge;
    c.buttonSize = UIButtonConfigurationSizeLarge;
    play.configuration = c;
    [play addTarget:self action:@selector(play) forControlEvents:UIControlEventPrimaryActionTriggered];
    UIView *footer = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 320, 96)];
    play.translatesAutoresizingMaskIntoConstraints = NO;
    [footer addSubview:play];
    [NSLayoutConstraint activateConstraints:@[
        [play.centerXAnchor constraintEqualToAnchor:footer.centerXAnchor],
        [play.centerYAnchor constraintEqualToAnchor:footer.centerYAnchor],
        [play.widthAnchor constraintEqualToConstant:280],
    ]];
    self.tableView.tableFooterView = footer;
}
- (NSInteger)numberOfSectionsInTableView:(UITableView *)tv { return self.sections.count + 1; }
- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)section
{
    return section < (NSInteger)self.sections.count ? (NSInteger)[self rowsIn:section].count : 1;
}
- (NSString *)tableView:(UITableView *)tv titleForHeaderInSection:(NSInteger)section
{
    return section < (NSInteger)self.sections.count ? self.sections[section] : nil;
}
- (NSString *)tableView:(UITableView *)tv titleForFooterInSection:(NSInteger)section
{
    if (section != (NSInteger)self.sections.count) return nil;
    return @"Greyed-out settings are set by Documents/x2_env.txt. Your changes are kept for the next start; settings you leave alone follow the tested defaults of newer builds.";
}
- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip
{
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    if (ip.section == (NSInteger)self.sections.count) {
        cell.textLabel.text = @"Reset to tested defaults";
        cell.textLabel.textColor = UIColor.systemRedColor;
        cell.selectionStyle = UITableViewCellSelectionStyleDefault;
        return cell;
    }
    X2Setting *s = [self rowsIn:ip.section][ip.row];
    NSString *v = self.values[s.env];
    cell.textLabel.text = s.label;
    cell.detailTextLabel.text = s.fixed ? [NSString stringWithFormat:@"x2_env.txt: %@", v] : s.note;
    cell.detailTextLabel.textColor = UIColor.secondaryLabelColor;
    cell.detailTextLabel.numberOfLines = 0;
    UIControl *control;
    if ([s.kind isEqualToString:@"toggle"]) {
        UISwitch *sw = [UISwitch new];
        sw.on = [v isEqualToString:s.on];
        [sw addAction:[UIAction actionWithHandler:^(UIAction *a) {
            self.values[s.env] = ((UISwitch *)a.sender).on ? s.on : s.off;
        }] forControlEvents:UIControlEventValueChanged];
        control = sw;
    } else if ([s.kind isEqualToString:@"choice"]) {
        NSMutableArray *titles = [NSMutableArray array];
        for (NSArray<NSString *> *o in s.options) [titles addObject:o[1]];
        UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:titles];
        for (NSUInteger i = 0; i < s.options.count; i++) if ([s.options[i][0] isEqualToString:v]) seg.selectedSegmentIndex = i;
        [seg addAction:[UIAction actionWithHandler:^(UIAction *a) {
            self.values[s.env] = s.options[((UISegmentedControl *)a.sender).selectedSegmentIndex][0];
        }] forControlEvents:UIControlEventValueChanged];
        [seg sizeToFit];
        control = seg;
    } else {
        __weak UITableViewCell *weakCell = cell;
        UISlider *slider = [[UISlider alloc] initWithFrame:CGRectMake(0, 0, 200, 31)];
        slider.minimumValue = s.min; slider.maximumValue = s.max; slider.value = v.doubleValue;
        [slider addAction:[UIAction actionWithHandler:^(UIAction *a) {
            UISlider *sl = (UISlider *)a.sender;
            double x = s.step > 0 ? s.min + round((sl.value - s.min) / s.step) * s.step : sl.value;
            sl.value = x;
            self.values[s.env] = [NSString stringWithFormat:@"%g", x];
            weakCell.detailTextLabel.text = self.values[s.env];
        }] forControlEvents:UIControlEventValueChanged];
        control = slider;
    }
    control.enabled = !s.fixed;
    cell.accessoryView = control;
    cell.textLabel.enabled = !s.fixed;
    return cell;
}
- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip
{
    [tv deselectRowAtIndexPath:ip animated:YES];
    if (ip.section != (NSInteger)self.sections.count) return;
    for (X2Setting *s in self.settings) if (!s.fixed) self.values[s.env] = s.def;
    fprintf(stderr, "x2 launcher: settings reset to the tested defaults\n");
    [tv reloadData];
}
- (void)play
{
    apply(self.settings, self.values, YES);
    void (^start)(void) = self.start;
    self.start = nil;
    if (start) start();
}
@end

void x2_launcher_run(UIWindow *window, void (^start)(void))
{
    NSArray<X2Setting *> *settings = load_settings();
    NSMutableDictionary *values = initial_values(settings);
    const char *show = getenv("X2_LAUNCHER");
    if (!settings.count || (show && !strcmp(show, "0"))) {
        apply(settings, values, NO);
        start();
        return;
    }
    X2LauncherController *vc = [[X2LauncherController alloc] initWithStyle:UITableViewStyleInsetGrouped];
    vc.settings = settings; vc.values = values; vc.start = start;
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:vc];
    nav.navigationBar.prefersLargeTitles = YES;
    nav.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    window.rootViewController = nav;
    [window makeKeyAndVisible];
}

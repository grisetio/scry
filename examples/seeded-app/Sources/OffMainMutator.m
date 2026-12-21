#import "OffMainMutator.h"

void scry_off_main_mutate_label(NSTextField *label, NSView *view, NSString *value) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [label setStringValue:value];
        [view setNeedsDisplay:YES];
    });
}

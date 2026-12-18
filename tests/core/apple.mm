// tests/core/apple.mm - what pyco-base-tests and pyco-base-case ask of the platform for
// themselves on Apple, where it wants Objective-C: the suite's other platform calls (IOPMLib's,
// libproc's) are C and stand in run_tests.cpp.

#import <AppKit/AppKit.h> // NSMenuItem, for the chain's stand-in
#import <Foundation/Foundation.h>

// The activity, held to the process's exit: under ARC a token nobody holds is released, and an
// activity whose token goes is an activity ended.
static id _held_activity = nil;

// The suite is a measurement, and says so for as long as it runs. A process that has been an
// application for a while is put in App Nap by AppKit at its first rest in the platform's wait - its
// main thread at the background's priority and its timers coalesced - and a process with no window
// on show is never brought out of it: every timing asked after that rest would be a napped process's,
// three to five times its own. An activity the user is waiting on holds the nap off; this form keeps
// no power assertion of any kind, the display's and idle sleep's included, which the display case
// asks of the OS.
void _suite_hold_activity()
{
    _held_activity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep reason:@"pyco-base-tests measures"];
}

// A responder of AppKit's chain, stood in for: what a file panel's field is to an
// Edit role where the system's window is key. It answers copy:, and validates an item whose action is copy: alone - so
// a case shows it is asked with the standard item, never the bar's own (whose action is the bar's target's) - and
// counts both.
@interface PycoCaseChainResponder : NSObject <NSMenuItemValidation>
@property(nonatomic) uint32_t validated;
@property(nonatomic) uint32_t copied;
- (void)copy:(id)sender;
@end

@implementation PycoCaseChainResponder
- (BOOL)validateMenuItem:(NSMenuItem *)item
{
    self.validated++;
    return [item action] == @selector(copy:);
}
- (void)copy:(id)sender
{
    (void)sender;
    self.copied++;
}
@end

void *_case_chain_responder_make() { return (__bridge_retained void *)[[PycoCaseChainResponder alloc] init]; }

void _case_chain_responder_counts(void *responder, uint32_t *validated, uint32_t *copied)
{
    PycoCaseChainResponder *held = (__bridge PycoCaseChainResponder *)responder;
    *validated = held.validated;
    *copied = held.copied;
}

void _case_chain_responder_free(void *responder) { (void)(__bridge_transfer PycoCaseChainResponder *)responder; }

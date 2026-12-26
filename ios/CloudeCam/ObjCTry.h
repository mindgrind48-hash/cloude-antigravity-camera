#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// Executes an Objective-C/AVFoundation block while catching NSException so unexpected
/// hardware/driver exceptions on iOS become recoverable Swift errors instead of hard crashes.
BOOL CloudeTryObjC(void (NS_NOESCAPE ^block)(void), NSError * _Nullable * _Nullable error);

NS_ASSUME_NONNULL_END

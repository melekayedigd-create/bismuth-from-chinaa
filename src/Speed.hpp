#pragma once
namespace speed {
    // Call once per frame on the drawing thread with the time its work took.
    void frameWork(long long nanoseconds);
}

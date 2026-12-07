# Typed object pool

`memory::object_pool<T>` is a non-owning typed adapter over a
`memory_resource`. Its constructor takes a resource reference; the resource
and its backing state must outlive the pool and every object allocated through
it. Copies refer to the same resource. The pool does not track or destroy live
objects on destruction; the caller must destroy each successful allocation.
Storage reuse and capacity are properties of the backing resource.

`try_create(args...)` requests `sizeof(T)` bytes aligned to `alignof(T)` and
constructs `T` in that storage. It returns null on allocation failure. A
constructor exception propagates after storage is returned to the resource.
It is `noexcept` when the selected constructor is nonthrowing, and can be used
in builds without exceptions with a nonthrowing constructor. Allocation and
blocking behavior depend on the resource and constructor.

`destroy(pointer)` destroys a live object previously returned by a pool using
the same resource, then returns its storage. Null is accepted. `T` must have a
nonthrowing destructor. Passing a stale, foreign, or already destroyed pointer
is invalid. Destruction may block if the destructor or resource does.

The adapter has no mutable allocation state. Concurrent operations require
the backing resource and the involved objects to support those operations;
the caller must synchronize access to an individual object and its lifetime.

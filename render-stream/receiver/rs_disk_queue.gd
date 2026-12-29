class_name RsDiskQueue
extends RefCounted
## File reads or writes on a worker thread, one after another, in the order they were asked for.
## The owner collects what is done with take() and must call flush() or close() before it lets go:
## the running task does not keep this object alive. Without threads (a web export) a job runs
## when it is added.

var _mutex := Mutex.new()
var _jobs: Array[Dictionary] = []
var _done: Array[Dictionary] = []
## The WorkerThreadPool task that empties _jobs, or -1.
var _task: int = -1
var _running: bool = false
## Jobs added and not yet taken. Main thread only.
var _open: int = 0


## `work` takes `job` on the worker and answers a Dictionary that take() returns. It must not touch
## anything that the main thread changes.
func add(work: Callable, job: Dictionary) -> void:
	_open += 1
	if not OS.has_feature("threads"):
		_done.append(work.call(job))
		return
	_mutex.lock()
	_jobs.append({"work": work, "job": job})
	var start: bool = not _running
	_running = true
	_mutex.unlock()
	if start:
		_join()
		_task = WorkerThreadPool.add_task(_run, false, "render stream files")


func _run() -> void:
	while true:
		_mutex.lock()
		if _jobs.is_empty():
			_running = false
			_mutex.unlock()
			return
		var next: Dictionary = _jobs.pop_front()
		_mutex.unlock()
		var work: Callable = next["work"]
		var answer: Dictionary = work.call(next["job"])
		_mutex.lock()
		_done.append(answer)
		_mutex.unlock()


## The answers of the jobs finished since the last call.
func take() -> Array[Dictionary]:
	if _open == 0:
		return []
	_mutex.lock()
	var out: Array[Dictionary] = _done
	_done = []
	_mutex.unlock()
	_open -= out.size()
	return out


func idle() -> bool:
	return _open == 0


## Waits until every job has run. Their answers are still there for take().
func flush() -> void:
	_join()


## Drops the jobs that have not started and waits for the one that has.
func close() -> void:
	_mutex.lock()
	_open -= _jobs.size()
	_jobs.clear()
	_mutex.unlock()
	_join()


func _join() -> void:
	if _task >= 0:
		WorkerThreadPool.wait_for_task_completion(_task)
		_task = -1

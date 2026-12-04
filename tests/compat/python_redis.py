# P4.11: il client Python "redis" contro il Redis compatibile di SegVault. Uso: python3 python_redis.py PORTA
import sys, threading, time
import redis

port = int(sys.argv[1])
r = redis.Redis(host="127.0.0.1", port=port, decode_responses=True, protocol=2)
ok = fail = 0
def check(cond, what):
    global ok, fail
    if cond: ok += 1
    else: fail += 1; print("FAIL redis-py:", what)
check(r.ping(), "ping")
check(r.set("a", "1") and r.get("a") == "1" and r.set("a", "2", nx=True) is None, "set / get / nx")
r.setex("s", 1, "x"); time.sleep(1.2); check(r.get("s") is None, "setex expiry")
check(r.incr("n") == 1 and r.incrby("n", 10) == 11, "incr")
r.hset("h", mapping={"x": "1", "y": "2"}); check(r.hgetall("h") == {"x": "1", "y": "2"}, "hash")
r.rpush("l", "a", "b"); check(r.lrange("l", 0, -1) == ["a", "b"], "list")
r.zadd("z", {"a": 1, "b": 2}); check(r.zrangebyscore("z", 1, 2, withscores=True) == [("a", 1.0), ("b", 2.0)], "zset")
p = r.pipeline(transaction=True); p.set("t", "v"); p.incr("tn"); check(p.execute() == [True, 1], "transaction")
threading.Thread(target=lambda: (time.sleep(0.3), redis.Redis(port=port, protocol=2).rpush("q", "j"))).start()
check(r.blpop("q", timeout=5) == ("q", "j"), "blpop")
ps = r.pubsub(); ps.subscribe("c"); time.sleep(0.1); ps.get_message(timeout=1)
r.publish("c", "m"); m = ps.get_message(timeout=2); check(m and m["data"] == "m", "pubsub")
r.flushdb()
print(f"redis-py: {fail} of {ok + fail} checks FAILED" if fail else f"OK redis-py: {ok} checks")
sys.exit(1 if fail else 0)

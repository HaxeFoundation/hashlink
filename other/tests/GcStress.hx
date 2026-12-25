/**
	Stress test for the GC write barriers : several threads are moving references between all the kind of
	mutable storages while allocating, and check that nothing gets lost or corrupted.
	Run it with HL_GC_VERIFY=1 to check the marking and overwrite the freed blocks.
**/
class Leaf {
	public var id : Int;
	public var check : Int;
	public var name : String;
	public var next : Leaf;
	public function new(id) {
		this.id = id;
		check = id ^ 0x5A5A5A;
		name = "leaf" + id;
	}
	public function validate() {
		var l = this;
		while( l != null ) {
			if( l.check != l.id ^ 0x5A5A5A || l.name != "leaf" + l.id )
				throw "Corrupted leaf " + l.id + " " + l.name;
			l = l.next;
		}
	}
}

@:struct class Pair {
	public var a : Leaf;
	public var n : Int;
	public var b : Leaf;
	public function new() {}
}

enum Value {
	None;
	One( l : Leaf );
	Two( a : Leaf, n : Int, b : Leaf );
}

typedef Virt = { a : Leaf, n : Int, b : Leaf };

class Holder {
	public var leaf : Leaf;
	public var arr : Array<Leaf>;
	public var narr : hl.NativeArray<Leaf>;
	public var ints : Map<Int,Leaf>;
	public var strings : Map<String,Leaf>;
	public var objects : Map<Leaf,Leaf>;
	public var dyn : Dynamic;
	public var virt : Virt;
	public var value : Value;
	public var atomic : hl.NativeArray<Leaf>;
	public var buffer : StringBuf;
	public var bufferLen : Int;
	public var call : Void -> Leaf;
	@:packed public var pair : Pair;
	public var atomicObj : haxe.atomic.AtomicObject<Leaf>;
	public var carr : hl.CArray<Pair>;
	public var setCapture : Leaf -> Leaf;
	public function new() {
		arr = [];
		narr = new hl.NativeArray(16);
		atomic = new hl.NativeArray(1);
		ints = new Map();
		strings = new Map();
		objects = new Map();
		dyn = {};
		value = None;
		virt = { a : null, n : 0, b : null };
		buffer = new StringBuf();
		bufferLen = 0;
		atomicObj = new haxe.atomic.AtomicObject((null:Leaf));
		carr = hl.CArray.alloc(Pair, 8);
		// captured and modified variable
		var cur : Leaf = null;
		setCapture = function(l) {
			var prev = cur;
			cur = l;
			return prev;
		};
	}
	public function setPair( p : Pair ) {
		pair = p;
	}
}

class GcStress {

	static var errors = 0;

	var holders : Array<Holder> = [];
	var seed : Int;
	var uid : Int;
	var count = 0;

	function new( seed, nholders ) {
		this.seed = seed;
		this.uid = seed << 24;
		for( i in 0...nholders )
			holders.push(new Holder());
	}

	function rnd( n : Int ) {
		seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF;
		return (seed >> 8) % n;
	}

	function leaf() {
		var l = new Leaf(uid++);
		if( rnd(4) == 0 ) l.next = new Leaf(uid++);
		if( rnd(16) == 0 && l.next != null ) l.next.next = new Leaf(uid++);
		return l;
	}

	// remove the only reference to a value from the holder
	function take( h : Holder, k : Int ) : Leaf {
		var l = null;
		switch( k ) {
		case 0: l = h.leaf; h.leaf = null;
		case 1: l = h.arr.shift();
		case 2: l = h.arr.pop();
		case 3: var i = rnd(16); l = h.narr[i]; h.narr[i] = null;
		case 4: var i = rnd(32); l = h.ints.get(i); h.ints.remove(i);
		case 5: var i = "k" + rnd(32); l = h.strings.get(i); h.strings.remove(i);
		case 6:
			for( o in h.objects.keys() ) {
				l = o;
				o.next = h.objects.get(o);
				h.objects.remove(o);
				break;
			}
		case 7: var f = "f" + rnd(12); l = Std.downcast((Reflect.field(h.dyn,f) : Dynamic),Leaf); Reflect.deleteField(h.dyn, f);
		case 8: l = h.virt.a; h.virt.a = h.virt.b; h.virt.b = null;
		case 9:
			switch( h.value ) {
			case None:
			case One(v): l = v;
			case Two(a,_,b): l = a; if( l != null && l.next == null ) l.next = b;
			}
			h.value = None;
		case 10: l = h.pair.a; h.pair.a = h.pair.b; h.pair.b = null;
		case 11: l = h.atomic[0]; h.atomic[0] = null;
		case 12: if( h.call != null ) { l = h.call(); h.call = null; }
		case 13: l = h.atomicObj.exchange(null);
		case 14: l = h.atomicObj.load(); if( h.atomicObj.compareExchange(l,null) != l ) throw "assert";
		case 15:
			var p = h.carr[rnd(8)];
			l = p.a;
			p.a = p.b;
			p.b = null;
			if( rnd(8) == 0 ) h.carr.blit(Pair, rnd(4), h.carr, rnd(4), 4);
		case 16: l = h.setCapture(null);
		case 17:
			// keep a value and remove all others
			for( v in h.ints ) { l = v; break; }
			if( rnd(4) == 0 ) h.ints.clear();
		case 18:
			for( v in h.strings ) { l = v; break; }
			if( rnd(4) == 0 ) h.strings.clear();
		}
		return l;
	}

	function put( h : Holder, k : Int, l : Leaf ) {
		switch( k ) {
		case 0: h.leaf = l;
		case 1: h.arr.push(l);
		case 2: h.arr.insert(rnd(h.arr.length + 1), l);
		case 3:
			h.narr[rnd(16)] = l;
			if( rnd(8) == 0 ) h.narr.blit(rnd(8), h.narr, rnd(8), 8);
		case 4: h.ints.set(rnd(32), l);
		case 5: h.strings.set("k" + rnd(32), l);
		case 6: h.objects.set(l, rnd(2) == 0 ? leaf() : null);
		case 7: Reflect.setField(h.dyn, "f" + rnd(12), rnd(6) == 0 ? (cast rnd(100) : Dynamic) : l);
		case 8:
			if( rnd(8) == 0 ) h.virt = { a : null, n : 0, b : l };
			h.virt.b = l;
			if( rnd(16) == 0 ) {
				var d : Dynamic = h.virt; // turns into dynobj
				d.extra = l;
				d.n = "string";
			}
		case 9: h.value = rnd(2) == 0 ? One(l) : Two(l, 5, leaf());
		case 10:
			var p = new Pair();
			p.a = h.pair.a;
			p.b = l;
			if( rnd(2) == 0 ) h.pair = p else h.pair.b = l;
		case 11: h.atomic[0] = l;
		case 12: h.call = function() return l;
		case 13: h.atomicObj.store(l);
		case 14: h.atomicObj.exchange(l);
		case 15: h.carr[rnd(8)].b = l;
		case 16: h.setCapture(l);
		case 17:
			// create several virtuals for the same object
			var d : Dynamic = { a : l, n : rnd(100), b : null };
			h.dyn = d;
			var v1 : { a : Leaf } = d;
			var tmp = leaf();
			var v2 : { b : Leaf, a : Leaf } = d;
			v2.b = tmp;
			var v3 : { n : Int } = d;
			if( v1.a != l || v2.a != l || d.b != tmp || v3.n != d.n ) throw "Corrupted virtual";
			h.virt = d;
		case 18:
			var p = new Pair();
			p.a = l;
			p.b = h.pair.b;
			h.setPair(p);
		}
	}

	function validate( h : Holder ) {
		inline function v( l : Leaf ) if( l != null ) l.validate();
		v(h.leaf);
		for( l in h.arr ) v(l);
		for( l in h.narr ) v(l);
		for( l in h.ints ) v(l);
		for( l in h.strings ) v(l);
		for( k => l in h.objects ) { v(k); v(l); }
		for( f in Reflect.fields(h.dyn) ) {
			var d : Dynamic = Reflect.field(h.dyn, f);
			if( d != null && !Std.isOfType(d,Int) ) v(Std.downcast(d,Leaf));
		}
		v(h.virt.a);
		v(h.virt.b);
		switch( h.value ) {
		case None:
		case One(l): v(l);
		case Two(a,_,b): v(a); v(b);
		}
		v(h.pair.a);
		v(h.pair.b);
		v(h.atomic[0]);
		if( h.call != null ) v(h.call());
		v(h.atomicObj.load());
		for( i in 0...8 ) { v(h.carr[i].a); v(h.carr[i].b); }
		var l = h.setCapture(null);
		v(l);
		h.setCapture(l);
	}

	function text( h : Holder ) {
		var n = h.bufferLen++;
		h.buffer.add("[" + n + "]");
		if( n == 200 ) {
			var b = new StringBuf();
			for( i in 0...201 ) b.add("[" + i + "]");
			if( b.toString() != h.buffer.toString() ) throw "Corrupted buffer";
			h.buffer = new StringBuf();
			h.bufferLen = 0;
		}
	}

	// native string buffer
	function print() {
		var a = new hl.NativeArray<Dynamic>(500);
		for( i in 0...500 ) a[i] = "str" + i;
		var str = Std.string(a);
		var parts = str.split("str");
		if( parts.length != 501 ) throw "Corrupted string " + str;
		for( i in 0...500 )
			if( Std.parseInt(parts[i+1]) != i ) throw "Corrupted string " + str;
	}

	function run( time : Float ) {
		var end = haxe.Timer.stamp() + time;
		var keep : Array<Leaf> = [for( i in 0...8 ) null];
		while( haxe.Timer.stamp() < end ) {
			for( i in 0...1000 ) {
				var h = holders[rnd(holders.length)];
				var l = take(h, rnd(19));
				var tmp = leaf(); // the value might only be on stack there
				var h2 = holders[rnd(holders.length)];
				if( l == null ) l = tmp;
				l.validate();
				if( rnd(4) == 0 ) {
					var k = rnd(8);
					var prev = keep[k];
					keep[k] = l;
					l = prev;
				}
				if( l != null ) put(h2, rnd(19), l);
				if( rnd(4) == 0 ) text(h);
				if( rnd(256) == 0 ) print();
				count++;
			}
			for( i in 0...20 )
				validate(holders[rnd(holders.length)]);
		}
		for( h in holders ) validate(h);
	}

	static function main() {
		var args = Sys.args();
		var threads = args[0] == null ? 4 : Std.parseInt(args[0]);
		var time = args[1] == null ? 10. : Std.parseFloat(args[1]);
		var nholders = args[2] == null ? 1000 : Std.parseInt(args[2]);
		var lock = new sys.thread.Lock();
		var queue = new sys.thread.Deque<Leaf>();
		var total = 0, mutex = new sys.thread.Mutex();
		for( i in 0...threads )
			sys.thread.Thread.create(function() {
				try {
					var s = new GcStress(i + 1, nholders);
					for( i in 0...200 ) queue.add(s.leaf());
					s.run(time);
					for( i in 0...200 ) queue.pop(true).validate();
					mutex.acquire();
					total += s.count;
					mutex.release();
				} catch( e : haxe.Exception ) {
					Sys.println("ERROR " + e.details());
					errors++;
				}
				lock.release();
			});
		for( i in 0...threads ) lock.wait();
		Sys.println((errors == 0 ? "OK " : "FAILED ") + total + " operations");
		Sys.exit(errors);
	}

}

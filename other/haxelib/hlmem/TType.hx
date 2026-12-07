package hlmem;

import format.hl.Data;
using format.hl.Tools;

class TType {
	public var tid : Int;
	public var t : HLType;
	public var closure : HLType;
	public var bmp : #if js haxe.io.Bytes #else hl.Bytes #end;
	public var hasPtr : Bool;
	public var isDyn : Bool;

	public var memFields : Array<TType>;
	public var memFieldsNames : Array<String>;

	public var constructs : Array<Array<TType>>;
	public var nullWrap : TType;
	public var ptrTags : haxe.io.Bytes;
	public var parentClass : TType;

	public var falsePositive = 0;
	public var falsePositiveIndexes : Array<Int> = [];

	public function new(tid, t, ?cl) {
		this.tid = tid;
		this.t = t;
		this.closure = cl;
		isDyn = t.isDynamic();
		switch( t ) {
		case HFun(_):
			hasPtr = cl != null && cl.isPtr();
		default:
			hasPtr = t.containsPointer();
		}
	}

	public function match( t : TType ) {
		if( t == this ) return true;
		if( parentClass != null ) return parentClass.match(t);
		return false;
	}

	function tagPtr( pos : Int ) {
		var p = pos >> 3;
		if( ptrTags == null || ptrTags.length <= p ) {
			var nc = haxe.io.Bytes.alloc(p + 1);
			if( ptrTags != null ) nc.blit(0, ptrTags, 0, ptrTags.length);
			ptrTags = nc;
		}
		ptrTags.set(p, ptrTags.get(p) | (1 << (pos & 7)));
	}

	function layoutObj( m : Memory, t : HLType, prefix : String, base : Int, record : Bool ) : { size : Int, pad : Int, largest : Int } {
		var p = switch( t ) {
		case HObj(p), HStruct(p): p;
		default: throw "assert";
		}
		var size, largest;
		if( p.tsuper != null ) {
			var l = layoutObj(m, p.tsuper, prefix, base, record);
			size = l.size - l.pad;
			largest = l.largest;
		} else {
			size = t.match(HStruct(_)) ? 0 : 1 << m.ptrBits; // type
			largest = size;
		}
		for( f in p.fields ) {
			switch( f.t ) {
			case HPacked({ v : st }):
				var l = layoutObj(m, st, prefix + f.name + ".", 0, false);
				if( l.largest > 0 && size % l.largest != 0 )
					size += l.largest - size % l.largest;
				if( l.largest > largest ) largest = l.largest;
				if( record ) layoutObj(m, st, prefix + f.name + ".", base + size, true);
				size += l.size;
			default:
				var sz = m.typeSize(f.t);
				size = align(size, sz);
				if( record && sz > 0 ) {
					var pos = base + size;
					memFields[pos >> m.ptrBits] = m.getType(f.t);
					memFieldsNames[pos >> m.ptrBits] = prefix + f.name;
					if( f.t.isPtr() ) tagPtr(pos >> m.ptrBits);
				}
				size += sz;
				if( sz > largest ) largest = sz;
			}
		}
		var pad = largest > 0 && size % largest != 0 ? largest - size % largest : 0;
		return { size : size + pad, pad : pad, largest : largest };
	}

	public function buildTypes( m : Memory, tvoid : TType ) {
		if( !hasPtr ) return;

		// layout of data inside memory
		inline function fill(fields:Array<TType>, pos:Int) {
			if( m.is64 ) {
				for( i in 0...pos >> m.ptrBits )
					if( fields[i] == null )
						fields[i] = tvoid;
			} else {
				// fill two slots for 64bit data
				var i = pos >> m.ptrBits;
				while( --i >= 0 )
					if( fields[i] == null )
						fields[i] = (fields[i-1] == null || fields[i-1].t != HF64) ? tvoid : fields[i-1];
			}
		}

		switch( t ) {
		case HObj(_), HStruct(_):
			memFields = [];
			memFieldsNames = [];
			var l = layoutObj(m, t, "", 0, true);
			fill(memFields, l.size - l.pad);
		case HEnum(e):
			constructs = [];
			for( c in e.constructs ) {
				var pos = (1<<m.ptrBits) + 4; // type + index
				var fields = [];
				for( t in c.params ) {
					var size = m.typeSize(t);
					pos = align(pos, size);
					fields[pos>>m.ptrBits] = m.getType(t);
					if( t.isPtr() ) tagPtr(pos >> m.ptrBits);
					pos += size;
				}
				fill(fields, pos);
				constructs.push(fields);
			}
		case HVirtual(fl):
			memFields = [
				tvoid, // type
				m.getType(HDyn), // obj
				m.getType(HDyn), // next
			];
			memFieldsNames = [];
			var pos = (fl.length + 3) << m.ptrBits;
			tagPtr(1);
			tagPtr(2);
			for( f in fl ) {
				var size = m.typeSize(f.t);
				pos = align(pos, size);
				memFields[pos >> m.ptrBits] = m.getType(f.t);
				memFieldsNames[pos >> m.ptrBits] = f.name;
				if( f.t.isPtr() ) tagPtr(pos >> m.ptrBits);
				pos += size;
			}

			fill(memFields, pos);
			// keep null our fields pointers since they might point to a DynObj data head
			for( i in 0...fl.length )
				memFields[i+3] = null;
		case HNull(t):
			if( m.is64 )
				memFields = [tvoid, m.getType(t)];
			else
				memFields = [tvoid, tvoid, m.getType(t), tvoid];
		case HFun(_):
			memFields = [tvoid, tvoid, tvoid, m.getType(closure)];
		default:
		}
	}

	inline function align(pos, size) {
		var d = size <= 1 ? 0 : pos & (size - 1);
		if( d != 0 ) pos += size - d;
		return pos;
	}

	public function toString() {
		switch( t ) {
		case HAbstract("roots"):
			return Analyzer.withColor("roots", Green);
		case HAbstract(p):
			return p;
		case HFun(_), HMethod(_):
			return 'Function(${t.toString()})';
		default:
			return t.toString();
		}
	}

}

/* A module using another (imported again by the program: read once). */
module geo::shape;
import geo::vec as v;

struct rect { v::v2 min, max; };

static const int unit = 1; /* (private: importers never see it) */

int area(struct rect r)
{
	v::v2 d = { r.max.x - r.min.x, r.max.y - r.min.y };
	return d.x * d.y * unit;
}

v::v2 corner(struct rect r)
{
	return v::add(r.min, r.max);
}

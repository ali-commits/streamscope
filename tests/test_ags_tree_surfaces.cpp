// SPDX-License-Identifier: MIT
#include "../src/ags_wine_wayland.hpp"

#include <cassert>
#include <memory>

// Stands in for XdgTreeSurface_t: counts the commits (held buffers) still alive.
static int s_nAlive = 0;
struct Commit
{
	Commit() { s_nAlive++; }
	~Commit() { s_nAlive--; }
};
struct Surface
{
	std::unique_ptr<Commit> commit;
};

int main()
{
	using namespace ags_wine_wayland;
	TreeSurfaces<Surface> tree;
	bool bNew = false;

	// First commit of a surface is new; the next replaces its buffer.
	Surface *pSurface = tree.commit( 7, bNew );
	assert( pSurface && bNew );
	pSurface->commit = std::make_unique<Commit>();
	pSurface = tree.commit( 7, bNew );
	assert( pSurface && !bNew );
	pSurface->commit = std::make_unique<Commit>();
	assert( s_nAlive == 1 );

	// A gone entry frees the commit at once, even when the window is never painted again.
	assert( tree.gone( 7 ) == 1 );
	assert( s_nAlive == 0 && !tree.contains( 7 ) );

	// A commit for a surface already gone is refused.
	assert( !tree.commit( 7, bNew ) && !bNew );
	assert( tree.size() == 0 );
	// Serial 0 (no surface info) never gets an entry.
	assert( !tree.commit( 0, bNew ) );

	// A new surface at the old one's address has a new serial: it does not inherit the old commit.
	tree.end_batch();
	tree.commit( 8, bNew )->commit = std::make_unique<Commit>();
	assert( tree.gone( 8 ) == 1 && s_nAlive == 0 );
	pSurface = tree.commit( 9, bNew );
	assert( pSurface && bNew && !pSurface->commit );
	assert( !tree.find( 8 ) && tree.find( 9 ) == pSurface );

	// A swapchain's surface that lives on: dropped, and its next commit is taken.
	pSurface->commit = std::make_unique<Commit>();
	assert( tree.drop( 9 ) == 1 && s_nAlive == 0 );
	assert( tree.commit( 9, bNew ) && bNew );

	// Surfaces that left the tree are forgotten; the live ones stay.
	tree.commit( 10, bNew )->commit = std::make_unique<Commit>();
	tree.commit( 11, bNew )->commit = std::make_unique<Commit>();
	tree.keep_only( { 9, 11 } );
	assert( tree.contains( 9 ) && !tree.contains( 10 ) && tree.contains( 11 ) && s_nAlive == 1 );
	tree.keep_only( {} );
	assert( tree.size() == 0 && s_nAlive == 0 );
	return 0;
}

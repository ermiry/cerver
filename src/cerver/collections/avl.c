#include <stdbool.h>
#include <stdlib.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/collections/avl.h"
#include "cerver/collections/internal.h"

static void *avl_internal_get_node_data (
	AVLTree *tree, void *id, Comparator comparator
);

static void avl_internal_clear_tree (
	AVLNode **node, void (*destroy)(void *data)
);

static unsigned int avl_insert_node_r (
	AVLNode **parent, Comparator comparator, void *id, char *flag
);

static void *avl_remove_node_r (
	AVLTree *tree, AVLNode **parent, Comparator comparator, void *id, char *flag
);

unsigned int avl_clear_tree (
	AVLTree *tree, void (*destroy)(void *data)
);

static AVLTree *avl_new (void) {

	AVLTree *tree = (AVLTree *) malloc (sizeof (AVLTree));
	if (tree) {
		tree->root = NULL;

		tree->size = 0;

		tree->comparator = NULL;
		tree->destroy = NULL;

		tree->mutex = NULL;
	}

	return tree;

}

void avl_delete (AVLTree *tree) {

	if (tree) {
		avl_clear_tree (tree, tree->destroy);

		(void) pthread_mutex_destroy (tree->mutex);
		free (tree->mutex);

		free (tree);
	}

}

void avl_set_comparator (AVLTree *tree, Comparator comparator) {
	
	if (tree) tree->comparator = comparator;
	
}

void avl_set_destroy (AVLTree *tree, void (*destroy)(void *data)) {
	
	if (tree) tree->destroy = destroy;
	
}

AVLTree *avl_init (
	Comparator comparator, void (*destroy)(void *data)
) {

	AVLTree *tree = avl_new ();
	if (tree) {
		tree->comparator = comparator;
		tree->destroy = destroy;

		tree->mutex = (pthread_mutex_t *) malloc (sizeof (pthread_mutex_t));
		if (tree->mutex) {
			(void) pthread_mutex_init (tree->mutex, NULL);
		}

		else {
			free (tree);
			tree = NULL;
		}
	}

	return tree;

}

// returns TRUE if the tree is empty
bool avl_is_empty (AVLTree *tree) {

	bool retval = true;

	if (tree) {
		(void) pthread_mutex_lock (tree->mutex);

		retval = !(tree->root);

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// returns TRUE if the tree is NOT empty, a NULL tree is empty
bool avl_is_not_empty (AVLTree *tree) {

	bool retval = false;

	if (tree) {
		(void) pthread_mutex_lock (tree->mutex);

		retval = (tree->root);

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// returns the number of elements that are currently inserted in the tree
size_t avl_size (const AVLTree *avl) {

	size_t retval = 0;

	if (avl) {
		(void) pthread_mutex_lock (avl->mutex);

		retval = avl->size;

		(void) pthread_mutex_unlock (avl->mutex);
	}

	return retval;

}

// returns content of the required node
// option to pass a different comparator than the one that was originally set
void *avl_get_node_data (
	AVLTree *tree, void *id, Comparator comparator
) {

	void *data = NULL;

	if (tree && id) {
		Comparator comp = comparator ? comparator : tree->comparator;
		if (comp) {
			data = avl_internal_get_node_data (tree, id, comp);
		}
	}

	return data;

}

// works as avl_get_node_data () but this method is thread safe
// will lock tree mutex to perform search
void *avl_get_node_data_safe (
	AVLTree *tree, void *id, Comparator comparator
) {

	void *retval = NULL;

	if (tree && id) {
		(void) pthread_mutex_lock (tree->mutex);

		Comparator comp = comparator ? comparator : tree->comparator;
		if (comp) {
			retval = avl_internal_get_node_data (tree, id, comp);
		}

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// runs the method with the data of the node while the tree is locked,
// so another thread can not remove it in between
// returns 0 when the node was found, 1 when it was not or on error
unsigned int avl_get_node_data_apply (
	AVLTree *tree, void *id, Comparator comparator,
	void (*method)(void *data, void *method_args), void *method_args
) {

	unsigned int retval = 1;

	if (tree && id && method) {
		(void) pthread_mutex_lock (tree->mutex);

		Comparator comp = comparator ? comparator : tree->comparator;
		void *data = comp ? avl_internal_get_node_data (tree, id, comp) : NULL;
		if (data) {
			method (data, method_args);
			retval = 0;
		}

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// inserts a new node in the tree
// returns 0 on success, 1 on error
unsigned int avl_insert_node (
	AVLTree *tree, void *data
) {

	unsigned int retval = 1;

	if (tree && data) {
		char flag = 0;

		(void) pthread_mutex_lock (tree->mutex);

		if (!avl_insert_node_r (
			&(tree->root), tree->comparator, data, &flag)
		) {
			tree->size++;
			retval = 0;
		}

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// user function to remove a node
void *avl_remove_node (
	AVLTree *tree, void *data
) {

	void *retval = NULL;

	if (tree && data) {
		char flag = 0;

		(void) pthread_mutex_lock (tree->mutex);

		retval = avl_remove_node_r (
			tree, &tree->root, tree->comparator, data, &flag
		);

		if (retval) tree->size--;

		(void) pthread_mutex_unlock (tree->mutex);
	}

	return retval;

}

// the ones that are equal to the data are taken out until it is found, and they go back
static bool avl_remove_data_actual (AVLTree *tree, void *data) {

	char flag = 0;
	void *removed = avl_remove_node_r (tree, &tree->root, tree->comparator, data, &flag);

	bool found = (removed == data);
	if (removed && !found) {
		found = avl_remove_data_actual (tree, data);

		flag = 0;
		if (avl_insert_node_r (&tree->root, tree->comparator, removed, &flag)) tree->size--;
	}

	return found;

}

bool avl_remove_data (AVLTree *tree, void *data) {

	(void) pthread_mutex_lock (tree->mutex);

	const bool removed = avl_remove_data_actual (tree, data);
	if (removed) tree->size--;

	(void) pthread_mutex_unlock (tree->mutex);

	return removed;

}

// removes all nodes from an avl tree
// the nodes data is only destroyed if a destroy method is set
// returns 0 on success, 1 on error
unsigned int avl_clear_tree (
	AVLTree *tree, void (*destroy)(void *data)
) {

	unsigned int retval = 1;

	if (tree) {
		(void) pthread_mutex_lock (tree->mutex);

		void (*actual_destroy)(void *) = destroy ? destroy : tree->destroy;

		avl_internal_clear_tree (&tree->root, actual_destroy);
		tree->size = 0;

		(void) pthread_mutex_unlock (tree->mutex);

		retval = 0;
	}

	return retval;

}

#pragma region internal

static AVLNode *avl_node_new (void *data) {

	AVLNode *node = (AVLNode *) malloc (sizeof (AVLNode));

	if (node) {
		node->id = data;
		node->left = NULL;
		node->right = NULL;
		node->balance = 0;
	}

	return node;

}

static void *avl_internal_get_node_data (
	AVLTree *tree, void *id, Comparator comparator
) {

	int ret = 0;
	AVLNode *node = tree->root;
	while (node != NULL) {
		ret = comparator (node->id, id);

		if (ret < 0) node = node->right;
		else if (!ret) return node->id;
		else node = node->left;
	}

	return NULL;

}

static void avl_internal_clear_tree (
	AVLNode **node, void (*destroy)(void *data)
) {

	if (*node) {
		AVLNode *ptr = *node;
		avl_internal_clear_tree (&(ptr->right), destroy);
		avl_internal_clear_tree (&(ptr->left), destroy);

		if (destroy) destroy (ptr->id);
		// else free (ptr->id);

		free (ptr);
		*node = NULL;
	}

}

static void avl_right_rotation (AVLNode **parent) {

	AVLNode *aux = (*parent)->left;

	(*parent)->left = aux->right;
	aux->right = *parent;
	*parent = aux;

}

static void avl_left_rotation (AVLNode **parent) {

	AVLNode *aux = (*parent)->right;

	(*parent)->right = aux->left;
	aux->left = *parent;
	*parent = aux;

}

// fix balance based on given information
static void avl_balance_fix (
	AVLNode *parent, int dependency
) {

	parent->balance = 0;

	switch (dependency) {
		case -1:
			parent->left->balance  = 0;
			parent->right->balance = 1;
			break;
		case 0:
			parent->left->balance  = 0;
			parent->right->balance = 0;
			break;
		case 1:
			parent->left->balance  = -1;
			parent->right->balance = 0;
			break;

		default: break;
	}

}

// verify and treat an insertion in right subtree
static void avl_treat_left_insertion (
	AVLNode **parent, char *flag
) {

	(*parent)->balance--;

	switch ((*parent)->balance) {
		case 0: *flag = 0; break;

		case -2: {
			if ((*parent)->left->balance == -1) {
				avl_right_rotation (parent);
				(*parent)->balance = 0;
				(*parent)->right->balance = 0;
			} 
			
			else {
				if ((*parent)->left->right) {
					// the grandchild balance must be read before rotating
					int dependency = (*parent)->left->right->balance;

					avl_left_rotation (&(*parent)->left);
					avl_right_rotation (parent);
					avl_balance_fix (*parent, dependency);
				}
			}

			*flag = 0;
		} break;

		default: break;
	}

}

// verify and treat a insertion in left subtree
static void avl_treat_right_insertion (
	AVLNode **parent, char *flag
) {

	(*parent)->balance++;

	switch ((*parent)->balance) {
		case 0: *flag = 0; break;

		case 2: {
			if ((*parent)->right->balance == 1) {
				avl_left_rotation (parent);
				(*parent)->balance = 0;
				(*parent)->left->balance = 0;
			} 
			
			else {
				if ((*parent)->right->left) {
					// the grandchild balance must be read before rotating
					int dependency = (*parent)->right->left->balance;

					avl_right_rotation (&(*parent)->right);
					avl_left_rotation (parent);
					avl_balance_fix (*parent, dependency);
				}
			}

			*flag = 0;
		} break;

		default: break;
	}
}

// verify and treat a removal in left subtree
static void avl_treat_left_reduction (
	AVLNode **parent, char *flag
) {

	(*parent)->balance++;

	switch ((*parent)->balance) {
		case 1: *flag = 0; break;

		case 2: {
			if ((*parent)->right) {
				short shortcut = (*parent)->right->balance;
				switch (shortcut) {
					case 1: {
						avl_left_rotation (parent);
						(*parent)->balance = 0;
						(*parent)->left->balance = 0;
						*flag = 1;
					} break;

					case 0: {
						avl_left_rotation (parent);
						(*parent)->balance = -1;
						(*parent)->left->balance = 1;
						*flag = 0;
					} break;

					case -1: {
						shortcut = (*parent)->right->left->balance;
						avl_right_rotation (&(*parent)->right);
						avl_left_rotation (parent);
						avl_balance_fix (*parent, shortcut);
						*flag = 1;
					} break;
				}
			}
		} break;

		default: break;
	}

}

// verify and treat a removal in right subtree
static void avl_treat_right_reduction (
	AVLNode **parent, char *flag
) {

	(*parent)->balance--;

	switch ((*parent)->balance){
		case -1: *flag = 0; break;

		case -2: {
			if ((*parent)->left) {
				short shortcut = (*parent)->left->balance;
				switch (shortcut) {
					case -1: {
						avl_right_rotation (parent);
						(*parent)->balance = 0;
						(*parent)->right->balance = 0;
						*flag = 1;
					} break;
					case 0: {
						avl_right_rotation (parent);
						(*parent)->balance = 1;
						(*parent)->right->balance = -1;
						*flag = 0;
					} break;
					case 1: {
						shortcut = (*parent)->left->right->balance;
						avl_left_rotation (&(*parent)->left);
						avl_right_rotation (parent);
						avl_balance_fix (*parent, shortcut);
						*flag  = 1;
					} break;
				}
			}
		} break;

		default: break;
	}

}

// recursive function to insert in the tree
static unsigned int avl_insert_node_r (
	AVLNode **parent, Comparator comparator, void *id, char *flag
) {

	unsigned int retval = 1;

	// we are on a leaf, create node and set flag
	if (*parent == NULL){
		*parent = avl_node_new (id);
		if (*parent) {
			*flag = 1;
			retval = 0;
		}
	}
	
	else {
		if (comparator ((*parent)->id, id) > 0) {
			// go left
			retval = avl_insert_node_r (&(*parent)->left, comparator, id, flag);
			if (*flag == 1) avl_treat_left_insertion (&(*parent), flag);
		}

		else {
			// go right
			retval = avl_insert_node_r (&(*parent)->right, comparator, id, flag);
			if (*flag == 1) avl_treat_right_insertion (&(*parent), flag);
		}

		// old
		// switch (comparator ((*parent)->id, id)) {
		// 	// go left
		// 	case 1:
		// 		avl_insert_node_r (&(*parent)->left, comparator, id, flag);
		// 		if (*flag == 1) avl_treat_left_insertion (&(*parent), flag);
		// 		break;

		// 	// go right
		// 	case -1:
		// 	case  0:
		// 		avl_insert_node_r (&(*parent)->right, comparator, id, flag);
		// 		if (*flag == 1) avl_treat_right_insertion (&(*parent), flag);
		// 		break;

		// 	default: break;
		// }
	}

	return retval;

}

// recursive function to remove a node from the tree
static void *avl_remove_node_r (
	AVLTree *tree, AVLNode **parent, Comparator comparator, void *id, char *flag
) {

	if (*parent != NULL) {
		int ret = comparator ((*parent)->id, id);

		if (ret < 0) {
			void *data = avl_remove_node_r (
				tree, &(*parent)->right, comparator, id, flag
			);

			if (*flag == 1) avl_treat_right_reduction (&(*parent), flag);
			return data;
		}

		else if (!ret) {
			if ((*parent)->right != NULL && (*parent)->left != NULL) {
				AVLNode *ptr = (*parent)->right, copy = *(*parent);

				while (ptr->left != NULL) ptr = ptr->left;

				(*parent)->id = ptr->id;
				ptr->id = copy.id;

				void *data = avl_remove_node_r (
					tree, &(*parent)->right, comparator, id, flag
				);

				if (*flag == 1) avl_treat_right_reduction (&(*parent), flag);
				return data;
			}
			
			else {
				void *data = (*parent)->id;

				if ((*parent)->left != NULL) {
					AVLNode *p = (*parent)->left;
					*(*parent) = *(*parent)->left;
					free (p);

				} 
				
				else if ((*parent)->right != NULL) {
					AVLNode* p = (*parent)->right;
					*(*parent) = *(*parent)->right;
					free (p);
				} 
				
				else {
					// if (tree->destroy) tree->destroy ((*parent)->id);
					// else free ((*parent)->id);
					data = (*parent)->id;
					free (*parent);
					*parent = NULL;
				}

				*flag = 1;

				return data;
			}
		}

		else {
			void *data = avl_remove_node_r (
				tree, &(*parent)->left, comparator, id, flag
			);
			
			if (*flag == 1) avl_treat_left_reduction (&(*parent), flag);
			return data;
		}

		// old
		// switch (comparator ((*parent)->id, id)) {
		// 	case 1: {
		// 		void *data = avl_remove_node_r (tree, &(*parent)->left, comparator, id, flag);
		// 		if (*flag == 1) avl_treat_left_reduction (&(*parent), flag);
		// 		return data;
		// 	}

		// 	case -1: {
		// 		void *data = avl_remove_node_r (tree, &(*parent)->right, comparator, id, flag);
		// 		if (*flag == 1) avl_treat_right_reduction (&(*parent), flag);
		// 		return data;
		// 	}
			
		// 	case 0:
		// 		if ((*parent)->right != NULL && (*parent)->left != NULL) {
		// 			AVLNode *ptr = (*parent)->right, copy = *(*parent);

		// 			while (ptr->left != NULL) ptr = ptr->left;

		// 			(*parent)->id = ptr->id;
		// 			ptr->id = copy.id;

		// 			return avl_remove_node_r (tree, &(*parent)->right, comparator, id, flag);
		// 		}
				
		// 		else {
		// 			void *data = (*parent)->id;

		// 			if ((*parent)->left != NULL) {
		// 				AVLNode *p = (*parent)->left;
		// 				*(*parent) = *(*parent)->left;
		// 				free (p);

		// 			} 
					
		// 			else if ((*parent)->right != NULL) {
		// 				AVLNode* p = (*parent)->right;
		// 				*(*parent) = *(*parent)->right;
		// 				free (p);
		// 			} 
					
		// 			else {
		// 				// if (tree->destroy) tree->destroy ((*parent)->id);
		// 				// else free ((*parent)->id);
		// 				data = (*parent)->id;
		// 				free (*parent);
		// 				*parent = NULL;
		// 			}

		// 			*flag = 1;

		// 			return data;
		// 		}
		// 		break;

		// 	default: break;
		// }
	}

	return NULL;

}

#pragma endregion
